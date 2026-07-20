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
    // 生成所有贴图 (18种叶/花瓣/纸变体 + 其他类型)
    ptex::Texture textures[TEX_COUNT];

    // === 10种树叶变体 — 真实植物 ===
    // 叶1: 橡树 Oak — 卵形, 深绿, 锯齿
    { ptex::LeafParams p; p.width=128; p.height=128; p.hue=95; p.saturation=0.72f; p.lightness=0.35f;
      p.shape=ptex::LEAF_OVATE; p.aspectRatio=0.62f; p.serration=0.25f; p.veins=7; textures[TEX_LEAF1]=ptex::generateLeaf(p); }
    // 叶2: 银杏 Ginkgo — 扇形, 金黄
    { ptex::LeafParams p; p.width=128; p.height=128; p.seed=2; p.hue=50; p.saturation=0.88f; p.lightness=0.52f;
      p.shape=ptex::LEAF_FAN; p.aspectRatio=0.9f; p.serration=0.15f; p.veins=5; p.veinContrast=0.45f; textures[TEX_LEAF2]=ptex::generateLeaf(p); }
    // 叶3: 枫叶 Maple — 掌状5裂, 橙色
    { ptex::LeafParams p; p.width=128; p.height=128; p.seed=3; p.hue=28; p.saturation=0.92f; p.lightness=0.45f;
      p.shape=ptex::LEAF_PALMATE; p.aspectRatio=0.85f; p.serration=0.3f; p.veins=5; p.veinContrast=0.5f; textures[TEX_LEAF3]=ptex::generateLeaf(p); }
    // 叶4: 红枫 Red Maple — 掌状, 深红
    { ptex::LeafParams p; p.width=128; p.height=128; p.seed=4; p.hue=5; p.saturation=0.88f; p.lightness=0.4f;
      p.shape=ptex::LEAF_PALMATE; p.aspectRatio=0.8f; p.serration=0.35f; p.veins=5; p.veinContrast=0.55f; textures[TEX_LEAF4]=ptex::generateLeaf(p); }
    // 叶5: 柳叶 Willow — 披针形, 窄长
    { ptex::LeafParams p; p.width=128; p.height=128; p.seed=5; p.hue=75; p.saturation=0.5f; p.lightness=0.3f;
      p.shape=ptex::LEAF_LANCEOLATE; p.aspectRatio=0.45f; p.serration=0.1f; p.veins=5; p.veinContrast=0.3f; textures[TEX_LEAF5]=ptex::generateLeaf(p); }
    // 叶6: 紫叶李 Purple Plum — 心形, 紫色
    { ptex::LeafParams p; p.width=128; p.height=128; p.seed=6; p.hue=315; p.saturation=0.55f; p.lightness=0.32f;
      p.shape=ptex::LEAF_CORDATE; p.aspectRatio=0.75f; p.serration=0.1f; p.veins=7; p.veinContrast=0.4f; textures[TEX_LEAF6]=ptex::generateLeaf(p); }
    // 叶7: 竹叶 Bamboo — 倒披针形, 翠绿
    { ptex::LeafParams p; p.width=128; p.height=128; p.seed=7; p.hue=110; p.saturation=0.65f; p.lightness=0.38f;
      p.shape=ptex::LEAF_OBLANCEOLATE; p.aspectRatio=0.5f; p.serration=0.05f; p.veins=9; p.veinContrast=0.35f; textures[TEX_LEAF7]=ptex::generateLeaf(p); }
    // 叶8: 三叶草 Clover — 三出复叶, 嫩绿
    { ptex::LeafParams p; p.width=128; p.height=128; p.seed=8; p.hue=100; p.saturation=0.7f; p.lightness=0.42f;
      p.shape=ptex::LEAF_TRIFOILATE; p.aspectRatio=0.9f; p.serration=0.05f; p.veins=5; p.veinContrast=0.3f; textures[TEX_LEAF8]=ptex::generateLeaf(p); }
    // 叶9: 慈姑 Arrowhead — 箭形, 深绿
    { ptex::LeafParams p; p.width=128; p.height=128; p.seed=9; p.hue=85; p.saturation=0.68f; p.lightness=0.33f;
      p.shape=ptex::LEAF_SAGITTATE; p.aspectRatio=0.55f; p.serration=0.08f; p.veins=5; p.veinContrast=0.35f; textures[TEX_LEAF9]=ptex::generateLeaf(p); }
    // 叶10: 桂花 Osmanthus — 椭圆形, 深绿光泽
    { ptex::LeafParams p; p.width=128; p.height=128; p.seed=10; p.hue=105; p.saturation=0.6f; p.lightness=0.36f;
      p.shape=ptex::LEAF_ELLIPTIC; p.aspectRatio=0.55f; p.serration=0.0f; p.veins=6; p.veinContrast=0.3f; textures[TEX_LEAF10]=ptex::generateLeaf(p); }

    // === 10种花瓣变体 — 真实植物 ===
    // 瓣1: 樱花 Cherry Blossom — 圆瓣, 粉白
    { ptex::PetalParams p; p.width=128; p.height=128; p.shape=ptex::PETAL_ROUND;
      p.hue1=340; p.hue2=320; p.saturation=0.8f; p.lightness=0.72f; p.curl=0.15f; textures[TEX_PETAL1]=ptex::generatePetal(p); }
    // 瓣2: 玫瑰 Rose — 尖瓣, 深红
    { ptex::PetalParams p; p.width=128; p.height=128; p.seed=2; p.shape=ptex::PETAL_POINTED;
      p.hue1=355; p.hue2=340; p.saturation=0.92f; p.lightness=0.5f; p.curl=0.3f; textures[TEX_PETAL2]=ptex::generatePetal(p); }
    // 瓣3: 茉莉 Jasmine — 波浪, 纯白
    { ptex::PetalParams p; p.width=128; p.height=128; p.seed=3; p.shape=ptex::PETAL_WAVY;
      p.hue1=50; p.hue2=45; p.saturation=0.18f; p.lightness=0.9f; p.curl=0.4f; textures[TEX_PETAL3]=ptex::generatePetal(p); }
    // 瓣4: 向日葵 Sunflower — 匙瓣, 金黄
    { ptex::PetalParams p; p.width=128; p.height=128; p.seed=4; p.shape=ptex::PETAL_SPATULATE;
      p.hue1=50; p.hue2=35; p.saturation=0.95f; p.lightness=0.6f; p.curl=0.2f; textures[TEX_PETAL4]=ptex::generatePetal(p); }
    // 瓣5: 蝴蝶兰 Phalaenopsis — 蝶瓣, 紫
    { ptex::PetalParams p; p.width=128; p.height=128; p.seed=5; p.shape=ptex::PETAL_BUTTERFLY;
      p.hue1=280; p.hue2=265; p.saturation=0.7f; p.lightness=0.55f; p.curl=0.25f; textures[TEX_PETAL5]=ptex::generatePetal(p); }
    // 瓣6: 勿忘我 Forget-me-not — 凹瓣, 天蓝
    { ptex::PetalParams p; p.width=128; p.height=128; p.seed=6; p.shape=ptex::PETAL_NOTCHED;
      p.hue1=210; p.hue2=235; p.saturation=0.72f; p.lightness=0.6f; p.curl=0.1f; textures[TEX_PETAL6]=ptex::generatePetal(p); }
    // 瓣7: 康乃馨 Carnation — 皱边, 粉红
    { ptex::PetalParams p; p.width=128; p.height=128; p.seed=7; p.shape=ptex::PETAL_FRILLED;
      p.hue1=345; p.hue2=330; p.saturation=0.75f; p.lightness=0.65f; p.curl=0.2f; textures[TEX_PETAL7]=ptex::generatePetal(p); }
    // 瓣8: 剑兰 Gladiolus — 披针瓣, 橙红
    { ptex::PetalParams p; p.width=128; p.height=128; p.seed=8; p.shape=ptex::PETAL_LANCEOLATE;
      p.hue1=20; p.hue2=10; p.saturation=0.88f; p.lightness=0.55f; p.curl=0.25f; textures[TEX_PETAL8]=ptex::generatePetal(p); }
    // 瓣9: 茶花 Camellia — 倒卵瓣, 白
    { ptex::PetalParams p; p.width=128; p.height=128; p.seed=9; p.shape=ptex::PETAL_OBOVATE;
      p.hue1=0; p.hue2=350; p.saturation=0.08f; p.lightness=0.88f; p.curl=0.1f; textures[TEX_PETAL9]=ptex::generatePetal(p); }
    // 瓣10: 牵牛花 Morning Glory — 喇叭, 紫
    { ptex::PetalParams p; p.width=128; p.height=128; p.seed=10; p.shape=ptex::PETAL_TUBULAR;
      p.hue1=270; p.hue2=285; p.saturation=0.7f; p.lightness=0.55f; p.curl=0.15f; textures[TEX_PETAL10]=ptex::generatePetal(p); }

    // === 6种纸张变体 ===
    // 纸1: 白色光滑纸 (A4)
    { ptex::PaperParams p; p.width=128; p.height=128; p.hue=0; p.saturation=0.02f; p.lightness=0.92f;
      p.fiberDensity=15; textures[TEX_PAPER1]=ptex::generatePaper(p); }
    // 纸2: 米黄粗糙纸 (牛皮纸)
    { ptex::PaperParams p; p.width=128; p.height=128; p.seed=2; p.hue=35; p.saturation=0.2f; p.lightness=0.7f;
      p.fiberDensity=40; textures[TEX_PAPER2]=ptex::generatePaper(p); }
    // 纸3: 灰色纤维纸 (再生纸)
    { ptex::PaperParams p; p.width=128; p.height=128; p.seed=3; p.hue=220; p.saturation=0.05f; p.lightness=0.6f;
      p.fiberDensity=50; textures[TEX_PAPER3]=ptex::generatePaper(p); }
    // 纸4: 棕色包装纸
    { ptex::PaperParams p; p.width=128; p.height=128; p.seed=4; p.hue=25; p.saturation=0.3f; p.lightness=0.5f;
      p.fiberDensity=35; textures[TEX_PAPER4]=ptex::generatePaper(p); }
    // 纸5: 蓝色网格纸 (方格纸)
    { ptex::PaperParams p; p.width=128; p.height=128; p.seed=5; p.hue=210; p.saturation=0.1f; p.lightness=0.85f;
      p.fiberDensity=20; textures[TEX_PAPER5]=ptex::generatePaper(p); }
    // 纸6: 粉色旧纸 (信纸)
    { ptex::PaperParams p; p.width=128; p.height=128; p.seed=6; p.hue=340; p.saturation=0.1f; p.lightness=0.8f;
      p.fiberDensity=25; textures[TEX_PAPER6]=ptex::generatePaper(p); }
    // 3. 火焰 — 加大尺寸+提升alpha
    {
        ptex::FireParams p;
        p.width = 128; p.height = 256;
        textures[TEX_FIRE] = ptex::generateFire(p);
        // 提升火焰alpha到255
        for (size_t i = 0; i < textures[TEX_FIRE].data.size(); i += 4) {
            uint8_t& a = textures[TEX_FIRE].data[i+3];
            a = (uint8_t)std::min(255, (int)(a * 1.4f + 40));
        }
    }
    // 4. 雪花
    {
        ptex::SnowflakeParams p;
        p.width = 128; p.height = 128;
        p.thickness = 1.5f;
        textures[TEX_SNOWFLAKE] = ptex::generateSnowflake(p);
    }
    // 5. 蒲公英 — 加大到128x128, 提升alpha
    {
        ptex::Texture t;
        t.width = 128; t.height = 128;
        t.data.resize(128 * 128 * 4, 0);
        float cx = 64, cy = 64;
        for (int y = 0; y < 128; y++) {
            for (int x = 0; x < 128; x++) {
                float dx = x - cx, dy = y - cy;
                float r = sqrtf(dx*dx + dy*dy);
                // 中心球 (大)
                float core = clamp01(1.0f - r / 12.0f);
                // 辐射线 (蒲公英种子的毛绒)
                float angle = atan2f(dy, dx);
                float ray = 0;
                for (int i = 0; i < 16; i++) {
                    float a = i * 3.14159f / 8.0f;
                    float da = fabsf(angle - a);
                    da = fminf(da, 2*3.14159f - da);
                    if (da < 0.12f && r > 10 && r < 56) {
                        ray += (1.0f - r / 56.0f) * (1.0f - da / 0.12f);
                    }
                }
                // 柔光扩散
                float halo = clamp01(1.0f - r / 60.0f) * 0.15f;
                float alpha = std::max({core, clamp01(ray) * 0.6f, halo});
                uint8_t* px = &t.data[(y * 128 + x) * 4];
                px[0] = (uint8_t)(255 * alpha);
                px[1] = (uint8_t)(255 * alpha);
                px[2] = (uint8_t)(220 * alpha);
                px[3] = (uint8_t)(255 * alpha);
            }
        }
        textures[TEX_DANDELION] = t;
    }
    // 6. 雨滴 — 加宽+提高alpha
    {
        ptex::Texture t;
        t.width = 32; t.height = 64;
        t.data.resize(32 * 64 * 4, 0);
        for (int y = 0; y < 64; y++) {
            for (int x = 0; x < 32; x++) {
                float dx = (x - 16) / 8.0f;
                float dy = (y - 32) / 28.0f;
                float r = sqrtf(dx*dx*4.0f + dy*dy);
                float alpha = clamp01(1.0f - r);
                // 顶部渐细
                if (dy < -0.5f) alpha *= clamp01((dy + 1.0f) * 2.0f);
                alpha = clamp01(alpha * 1.2f);
                uint8_t* px = &t.data[(y * 32 + x) * 4];
                px[0] = (uint8_t)(180 * alpha);
                px[1] = (uint8_t)(210 * alpha);
                px[2] = (uint8_t)(255 * alpha);
                px[3] = (uint8_t)(240 * alpha);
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
    // 9. 蒸汽 — 提升alpha和亮度
    {
        ptex::SteamParams p;
        p.width = 128; p.height = 128;
        textures[TEX_STEAM] = ptex::generateSteam(p);
        // 提升蒸汽alpha — 从maxA=123提升到maxA=255
        for (size_t i = 0; i < textures[TEX_STEAM].data.size(); i += 4) {
            uint8_t& a = textures[TEX_STEAM].data[i+3];
            a = (uint8_t)std::min(255, (int)(a * 2.0f + 60));
            // 提升RGB亮度
            textures[TEX_STEAM].data[i] = (uint8_t)std::min(255, (int)(textures[TEX_STEAM].data[i] * 1.3f + 30));
            textures[TEX_STEAM].data[i+1] = (uint8_t)std::min(255, (int)(textures[TEX_STEAM].data[i+1] * 1.3f + 30));
            textures[TEX_STEAM].data[i+2] = (uint8_t)std::min(255, (int)(textures[TEX_STEAM].data[i+2] * 1.3f + 30));
        }
    }
    // 10. 火星 — 加大到64x64, 更亮辉光
    {
        ptex::Texture t;
        t.width = 64; t.height = 64;
        t.data.resize(64 * 64 * 4, 0);
        for (int y = 0; y < 64; y++) {
            for (int x = 0; x < 64; x++) {
                float dx = x - 32, dy = y - 32;
                float r = sqrtf(dx*dx + dy*dy);
                // 明亮核心
                float core = clamp01(1.0f - r / 5.0f);
                // 大范围辉光
                float glow = clamp01(1.0f - r / 30.0f);
                glow = powf(glow, 1.5f);
                float alpha = std::max(core, glow * 0.8f);
                uint8_t* px = &t.data[(y * 64 + x) * 4];
                px[0] = (uint8_t)(255 * alpha);
                px[1] = (uint8_t)(220 * alpha);
                px[2] = (uint8_t)(80 * alpha);
                px[3] = (uint8_t)(255 * alpha);
            }
        }
        textures[TEX_SPARK] = t;
    }
    // 11. 烟雾 — 提升alpha确保可见
    {
        ptex::SteamParams p;
        p.width = 128; p.height = 128;
        p.seed = 99;
        textures[TEX_SMOKE] = ptex::generateSteam(p);
        // 烟雾: 调灰, 但确保alpha足够高
        for (size_t i = 0; i < textures[TEX_SMOKE].data.size(); i += 4) {
            textures[TEX_SMOKE].data[i]   = (uint8_t)(textures[TEX_SMOKE].data[i]   * 0.35f);
            textures[TEX_SMOKE].data[i+1] = (uint8_t)(textures[TEX_SMOKE].data[i+1] * 0.35f);
            textures[TEX_SMOKE].data[i+2] = (uint8_t)(textures[TEX_SMOKE].data[i+2] * 0.35f);
            // alpha提升: 原来maxA=206→提升到255
            textures[TEX_SMOKE].data[i+3] = (uint8_t)std::min(255, (int)(textures[TEX_SMOKE].data[i+3] * 1.3f + 30));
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
    // 14. 水纹
    {
        ptex::WaterParams p;
        p.width = 128; p.height = 128;
        textures[TEX_WATER] = ptex::generateWater(p);
    }
    // 15. 毛玻璃
    {
        ptex::FrostedGlassParams p;
        p.width = 128; p.height = 128;
        textures[TEX_FROSTED_GLASS] = ptex::generateFrostedGlass(p);
    }
    // 16. 裂纹
    {
        ptex::CrackParams p;
        p.width = 128; p.height = 128;
        textures[TEX_CRACK] = ptex::generateCrack(p);
    }
    // 17. 柏林噪音
    {
        textures[TEX_PERLIN] = ptex::generatePerlin(128, 128, 42, 4.0f, 5);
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

// stb_image_write声明 (实现已在test_runner.cpp中)
#include "stb_image_write.h"

void ParticleTextureManager::saveAtlasPNGs(const char* dir) const {
    if (!atlas_.texture.valid()) return;
    // 1. 保存完整atlas
    std::string atlasPath = std::string(dir) + "\\particle_atlas_full.png";
    // atlas数据是RGBA, stb_image_write要求RGBA, 但注意Y方向(bottom-to-top)
    stbi_write_png(atlasPath.c_str(), atlas_.texture.width, atlas_.texture.height,
                   4, atlas_.texture.data.data(), atlas_.texture.width * 4);
    dbgPrint("[particle_tex] 保存atlas: %s (%dx%d %d槽位)\n",
             atlasPath.c_str(), atlas_.texture.width, atlas_.texture.height,
             (int)atlas_.entries.size());

    // 2. 保存每个槽位单独PNG
    static const char* slotNames[] = {
        "Leaf1_Oak", "Leaf2_Ginkgo", "Leaf3_Maple", "Leaf4_RedMaple",
        "Leaf5_Willow", "Leaf6_PurplePlum", "Leaf7_Bamboo", "Leaf8_Clover",
        "Leaf9_Arrowhead", "Leaf10_Osmanthus",
        "Petal1_Cherry", "Petal2_Rose", "Petal3_Jasmine",
        "Petal4_Sunflower", "Petal5_Phalaenopsis", "Petal6_Forgetme",
        "Petal7_Carnation", "Petal8_Gladiolus", "Petal9_Camellia", "Petal10_MorningGlory",
        "Paper1_White", "Paper2_Kraft", "Paper3_Recycle", "Paper4_Brown",
        "Paper5_BlueGrid", "Paper6_PinkOld",
        "Fire", "Snowflake", "Dandelion", "Rain", "Lightning", "Ice",
        "Steam", "Spark", "Smoke", "Laser", "Ink", "Water",
        "FrostedGlass", "Crack", "Perlin"
    };
    for (size_t i = 0; i < atlas_.entries.size() && i < 41; i++) {
        const auto& e = atlas_.entries[i];
        // 从atlas中提取子区域
        std::vector<uint8_t> subData((size_t)e.w * e.h * 4);
        for (int y = 0; y < e.h; y++) {
            memcpy(&subData[(size_t)y * e.w * 4],
                   atlas_.texture.pixel(e.x, e.y + y),
                   (size_t)e.w * 4);
        }
        char path[512];
        snprintf(path, sizeof(path), "%s\\tex_%02zd_%s.png",
                 dir, i, i < 41 ? slotNames[i] : "Unknown");
        stbi_write_png(path, e.w, e.h, 4, subData.data(), e.w * 4);
    }
    dbgPrint("[particle_tex] 保存了 %d 张单独贴图PNG\n", (int)atlas_.entries.size());
}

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
