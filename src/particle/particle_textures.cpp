// ============================================================================
// particle_textures.cpp — 粒子系统纹理管理器实现
// ============================================================================
#include "particle_textures.h"
#include "noise_engine.h"
#include "log.h"

using ptex::clamp01;
using ptex::packRGBA;

#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include "imgui_impl_opengl3_loader.h"
#include <GLFW/glfw3.h>
#include <cmath>
#include <algorithm>
#include <cstdio>

namespace particles {

// 手动加载glGenerateMipmap
typedef void (*PFN_GENMIPMAP)(void);
static PFN_GENMIPMAP pglGenerateMipmap = nullptr;

static void ensureGenMipmap() {
    if (!pglGenerateMipmap)
        pglGenerateMipmap = (PFN_GENMIPMAP)glfwGetProcAddress("glGenerateMipmap");
    if (!pglGenerateMipmap)
        dbgPrint("[particle_textures] glGenerateMipmap not available!\n");
}

// 缺失的GL常量
#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif
#ifndef GL_LINEAR_MIPMAP_LINEAR
#define GL_LINEAR_MIPMAP_LINEAR 0x2703
#endif


ParticleTextureManager* g_particleTextures = nullptr;

bool ParticleTextureManager::init() {
    if (initialized_) return true;
    generateAll();
    uploadToGPU();
    initialized_ = true;
    return atlasTexture_ != 0;
}

void ParticleTextureManager::shutdown() {
    if (atlasTexture_) {
        glDeleteTextures(1, &atlasTexture_);
        atlasTexture_ = 0;
    }
    atlas_.entries.clear();
    atlas_.texture.data.clear();
    initialized_ = false;
}

void ParticleTextureManager::generateAll() {
    // 生成所有14种贴图
    ptex::Texture textures[TEX_COUNT];

    // 0. 树叶 (绿色)
    {
        ptex::LeafParams p;
        p.width = 128; p.height = 128;
        p.hue = 90.0f; p.saturation = 0.7f; p.lightness = 0.35f;
        textures[TEX_LEAF] = ptex::generateLeaf(p);
    }
    // 1. 花瓣 (粉红色)
    {
        ptex::PetalParams p;
        p.width = 128; p.height = 128;
        p.hue1 = 340.0f; p.hue2 = 300.0f;
        p.saturation = 0.8f; p.lightness = 0.6f;
        textures[TEX_PETAL] = ptex::generatePetal(p);
    }
    // 2. 纸张
    {
        ptex::PaperParams p;
        p.width = 128; p.height = 128;
        textures[TEX_PAPER] = ptex::generatePaper(p);
    }
    // 3. 火焰
    {
        ptex::FireParams p;
        p.width = 128; p.height = 128;
        textures[TEX_FIRE] = ptex::generateFire(p);
    }
    // 4. 雪花
    {
        ptex::SnowflakeParams p;
        p.width = 128; p.height = 128;
        p.thickness = 1.5f;
        textures[TEX_SNOWFLAKE] = ptex::generateSnowflake(p);
    }
    // 5. 蒲公英 (小圆球+毛绒)
    {
        ptex::Texture t;
        t.width = 64; t.height = 64;
        t.data.resize(64 * 64 * 4, 0);
        // 简单圆球 + 周围辐射线
        float cx = 32, cy = 32;
        for (int y = 0; y < 64; y++) {
            for (int x = 0; x < 64; x++) {
                float dx = x - cx, dy = y - cy;
                float r = sqrtf(dx*dx + dy*dy);
                // 中心球
                float core = clamp01(1.0f - r / 6.0f) * 0.8f;
                // 辐射线
                float angle = atan2f(dy, dx);
                float ray = 0;
                for (int i = 0; i < 12; i++) {
                    float a = i * 3.14159f / 6.0f;
                    float da = fabsf(angle - a);
                    da = fminf(da, 2*3.14159f - da);
                    if (da < 0.1f && r > 5 && r < 28) {
                        ray += (1.0f - r / 28.0f) * (1.0f - da / 0.1f);
                    }
                }
                float alpha = std::max(core, clamp01(ray) * 0.5f);
                uint8_t* px = &t.data[(y * 64 + x) * 4];
                px[0] = (uint8_t)(240 * alpha);
                px[1] = (uint8_t)(240 * alpha);
                px[2] = (uint8_t)(200 * alpha);
                px[3] = (uint8_t)(255 * alpha);
            }
        }
        textures[TEX_DANDELION] = t;
    }
    // 6. 雨滴 (细长椭圆)
    {
        ptex::Texture t;
        t.width = 16; t.height = 64;
        t.data.resize(16 * 64 * 4, 0);
        for (int y = 0; y < 64; y++) {
            for (int x = 0; x < 16; x++) {
                float dx = (x - 8) / 4.0f;
                float dy = (y - 32) / 28.0f;
                float r = sqrtf(dx*dx*4.0f + dy*dy);
                float alpha = clamp01(1.0f - r) * 0.8f;
                // 顶部尖
                if (dy < -0.5f) alpha *= clamp01((dy + 1.0f) * 2.0f);
                uint8_t* px = &t.data[(y * 16 + x) * 4];
                px[0] = (uint8_t)(180 * alpha);
                px[1] = (uint8_t)(200 * alpha);
                px[2] = (uint8_t)(255 * alpha);
                px[3] = (uint8_t)(200 * alpha);
            }
        }
        textures[TEX_RAIN] = t;
    }
    // 7. 闪电
    {
        ptex::LightningParams p;
        p.width = 64; p.height = 128;
        textures[TEX_LIGHTNING] = ptex::generateLightning(p);
    }
    // 8. 冰
    {
        ptex::IceParams p;
        p.width = 128; p.height = 128;
        textures[TEX_ICE] = ptex::generateIce(p);
    }
    // 9. 蒸汽
    {
        ptex::SteamParams p;
        p.width = 128; p.height = 128;
        textures[TEX_STEAM] = ptex::generateSteam(p);
    }
    // 10. 火星 (小光点 + 辉光)
    {
        ptex::Texture t;
        t.width = 32; t.height = 32;
        t.data.resize(32 * 32 * 4, 0);
        for (int y = 0; y < 32; y++) {
            for (int x = 0; x < 32; x++) {
                float dx = x - 16, dy = y - 16;
                float r = sqrtf(dx*dx + dy*dy);
                float core = clamp01(1.0f - r / 3.0f);
                float glow = clamp01(1.0f - r / 16.0f);
                glow = powf(glow, 2.0f);
                float alpha = std::max(core, glow * 0.5f);
                uint8_t* px = &t.data[(y * 32 + x) * 4];
                px[0] = (uint8_t)(255 * alpha);
                px[1] = (uint8_t)(200 * alpha);
                px[2] = (uint8_t)(50 * alpha);
                px[3] = (uint8_t)(255 * alpha);
            }
        }
        textures[TEX_SPARK] = t;
    }
    // 11. 烟雾
    {
        ptex::SteamParams p;
        p.width = 128; p.height = 128;
        p.seed = 99;
        textures[TEX_SMOKE] = ptex::generateSteam(p);
        // 烟雾: 调暗颜色, alpha保持高以确保可见
        for (size_t i = 0; i < textures[TEX_SMOKE].data.size(); i += 4) {
            textures[TEX_SMOKE].data[i]   = (uint8_t)(textures[TEX_SMOKE].data[i]   * 0.25f);
            textures[TEX_SMOKE].data[i+1] = (uint8_t)(textures[TEX_SMOKE].data[i+1] * 0.25f);
            textures[TEX_SMOKE].data[i+2] = (uint8_t)(textures[TEX_SMOKE].data[i+2] * 0.25f);
            // alpha提升到至少60%
            textures[TEX_SMOKE].data[i+3] = (uint8_t)std::max((int)textures[TEX_SMOKE].data[i+3], (int)(textures[TEX_SMOKE].data[i+3] * 0.4f + 153));
        }
    }
    // 12. 激光
    {
        ptex::LaserParams p;
        p.width = 32; p.height = 128;
        textures[TEX_LASER] = ptex::generateLaser(p);
    }
    // 13. 墨渍
    {
        ptex::InkParams p;
        p.width = 128; p.height = 128;
        textures[TEX_INK] = ptex::generateInk(p);
    }

    // 构建图集
    atlas_ = ptex::TextureAtlas::build(textures, TEX_COUNT, 2);

    // 诊断: 检查每个贴图槽位的alpha分布
    for (int i = 0; i < TEX_COUNT && i < (int)atlas_.entries.size(); i++) {
        const auto& e = atlas_.entries[i];
        int nonZero = 0, total = 0, maxA = 0;
        for (int y = 0; y < e.h && (e.y + y) < atlas_.texture.height; y++) {
            for (int x = 0; x < e.w && (e.x + x) < atlas_.texture.width; x++) {
                const uint8_t* px = atlas_.texture.pixel(e.x + x, e.y + y);
                total++;
                if (px[3] > 0) { nonZero++; if (px[3] > maxA) maxA = px[3]; }
            }
        }
        dbgPrint("[particle_tex] slot=%d atlas(%d,%d %dx%d) alphaNonZero=%d/%d maxA=%d\n",
                 i, e.x, e.y, e.w, e.h, nonZero, total, maxA);
    }

    // 构建紧凑UV数组 [u0,v0,u1,v1] × count
    atlasUVData_.resize(atlas_.entries.size() * 4);
    for (size_t i = 0; i < atlas_.entries.size(); i++) {
        const auto& e = atlas_.entries[i];
        atlasUVData_[i*4+0] = e.u0;
        atlasUVData_[i*4+1] = e.v0;
        atlasUVData_[i*4+2] = e.u1;
        atlasUVData_[i*4+3] = e.v1;
    }
}

void ParticleTextureManager::uploadToGPU() {
    if (!atlas_.texture.valid()) return;
    ensureGenMipmap();
    glGenTextures(1, &atlasTexture_);
    glBindTexture(GL_TEXTURE_2D, atlasTexture_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8,
                 atlas_.texture.width, atlas_.texture.height, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, atlas_.texture.data.data());
    if (pglGenerateMipmap) pglGenerateMipmap();
    glBindTexture(GL_TEXTURE_2D, 0);
}

void ParticleTextureManager::regenerateSlot(TexSlot slot) {
    // 简化版: 重新生成并更新图集
    // 完整实现需要重新构建整个图集
    generateAll();
    if (atlasTexture_) {
        glBindTexture(GL_TEXTURE_2D, atlasTexture_);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                        atlas_.texture.width, atlas_.texture.height,
                        GL_RGBA, GL_UNSIGNED_BYTE, atlas_.texture.data.data());
        if (pglGenerateMipmap) pglGenerateMipmap();
    }
}

void ParticleTextureManager::regenerateLeaf(float hue) {
    // 可以在生成All时传入hue参数
    generateAll();
    if (atlasTexture_) {
        glBindTexture(GL_TEXTURE_2D, atlasTexture_);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                        atlas_.texture.width, atlas_.texture.height,
                        GL_RGBA, GL_UNSIGNED_BYTE, atlas_.texture.data.data());
        if (pglGenerateMipmap) pglGenerateMipmap();
    }
}

void ParticleTextureManager::regeneratePetal(float hue1, float hue2) {
    generateAll();
    if (atlasTexture_) {
        glBindTexture(GL_TEXTURE_2D, atlasTexture_);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                        atlas_.texture.width, atlas_.texture.height,
                        GL_RGBA, GL_UNSIGNED_BYTE, atlas_.texture.data.data());
        if (pglGenerateMipmap) pglGenerateMipmap();
    }
}

// 全局实例管理
bool initParticleTextures() {
    if (g_particleTextures) return true;
    g_particleTextures = new ParticleTextureManager();
    if (!g_particleTextures->init()) {
        delete g_particleTextures;
        g_particleTextures = nullptr;
        return false;
    }
    return true;
}

void shutdownParticleTextures() {
    if (g_particleTextures) {
        g_particleTextures->shutdown();
        delete g_particleTextures;
        g_particleTextures = nullptr;
    }
}

} // namespace particles
