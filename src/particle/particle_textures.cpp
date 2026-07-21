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

// 真实植物名称表
const VariantName g_leafNames[11] = {
    {u8"柳叶","Willow"}, {u8"枫叶","Maple"}, {u8"樟树叶","Camphor"},
    {u8"竹叶","Bamboo"}, {u8"梧桐叶","Sycamore"}, {u8"常春藤","Ivy"},
    {u8"银杏叶","Ginkgo"}, {u8"桑叶","Mulberry"}, {u8"樱桃叶","Cherry"},
    {u8"橡树叶","Oak"}, {u8"桦树叶","Birch"}
};
const VariantName g_petalNames[12] = {
    {u8"玫瑰","Rose"}, {u8"樱花","CherryBlossom"}, {u8"桃花","Peach"},
    {u8"玉兰花","Magnolia"}, {u8"茉莉花","Jasmine"}, {u8"彼岸花","SpiderLily"},
    {u8"菊花","Chrysanthemum"}, {u8"风信子","Hyacinth"}, {u8"月见草","EveningPrimrose"},
    {u8"茶花","Camellia"}, {u8"梅花","PlumBlossom"}, {u8"腊梅","Wintersweet"}
};

bool ParticleTextureManager::init() {
    if (initialized_) return true;
    generateAll();
    uploadToGPU();
    initialized_ = true;
    return atlasTexture_ != 0;
}

void ParticleTextureManager::generateAll() {
    // 生成所有149张贴图: 11叶+12瓣+10蒲公英+10纸+10火星+10萤火虫+10雪+10雨+10冰+10闪电+10火+10蒸+10烟+10烟花 + 6静态
    ptex::Texture textures[TEX_COUNT];
    uint32_t baseSeed = 12345;

    // === 11种树叶 (TEX_LEAF_BASE=0..10) ===
    { ptex::LeafParams lp; lp.width=128; lp.height=128;
      // 0: 柳叶 Willow — 披针形, 细长, 浅绿
      lp.seed=1;lp.hue=80;lp.saturation=0.55f;lp.lightness=0.35f;lp.shape=ptex::LEAF_LANCEOLATE;lp.aspectRatio=0.35f;lp.serration=0.05f;lp.veins=5;textures[0]=ptex::generateLeaf(lp);
      // 1: 枫叶 Maple — 鸡爪形(深裂5-7裂), 橙红
      lp.seed=2;lp.hue=25;lp.saturation=0.90f;lp.lightness=0.45f;lp.shape=ptex::LEAF_PALMATE;lp.aspectRatio=0.75f;lp.serration=0.25f;lp.veins=5;textures[1]=ptex::generateLeaf(lp);
      // 2: 樟树叶 Camphor — 卵形, 深绿, 革质
      lp.seed=3;lp.hue=110;lp.saturation=0.60f;lp.lightness=0.28f;lp.shape=ptex::LEAF_OVATE;lp.aspectRatio=0.55f;lp.serration=0.0f;lp.veins=7;textures[2]=ptex::generateLeaf(lp);
      // 3: 竹叶 Bamboo — 披针形, 翠绿
      lp.seed=4;lp.hue=120;lp.saturation=0.65f;lp.lightness=0.38f;lp.shape=ptex::LEAF_OBLANCEOLATE;lp.aspectRatio=0.40f;lp.serration=0.0f;lp.veins=9;textures[3]=ptex::generateLeaf(lp);
      // 4: 梧桐叶 Sycamore — 大掌状3-5裂(宽圆掌形), 黄绿
      lp.seed=5;lp.hue=70;lp.saturation=0.50f;lp.lightness=0.38f;lp.shape=ptex::LEAF_PALMATE;lp.aspectRatio=1.1f;lp.serration=0.1f;lp.veins=5;textures[4]=ptex::generateLeaf(lp);
      // 5: 常春藤 Ivy — 三出/心形, 暗绿
      lp.seed=6;lp.hue=95;lp.saturation=0.58f;lp.lightness=0.30f;lp.shape=ptex::LEAF_TRIFOILATE;lp.aspectRatio=0.85f;lp.serration=0.05f;lp.veins=5;textures[5]=ptex::generateLeaf(lp);
      // 6: 银杏叶 Ginkgo — 扇形, 金黄
      lp.seed=7;lp.hue=48;lp.saturation=0.85f;lp.lightness=0.55f;lp.shape=ptex::LEAF_FAN;lp.aspectRatio=0.9f;lp.serration=0.1f;lp.veins=5;textures[6]=ptex::generateLeaf(lp);
      // 7: 桑叶 Mulberry — 心形, 墨绿
      lp.seed=8;lp.hue=100;lp.saturation=0.62f;lp.lightness=0.32f;lp.shape=ptex::LEAF_CORDATE;lp.aspectRatio=0.70f;lp.serration=0.2f;lp.veins=7;textures[7]=ptex::generateLeaf(lp);
      // 8: 樱桃叶 Cherry — 椭圆披针, 中绿
      lp.seed=9;lp.hue=85;lp.saturation=0.60f;lp.lightness=0.35f;lp.shape=ptex::LEAF_LANCEOLATE;lp.aspectRatio=0.50f;lp.serration=0.15f;lp.veins=6;textures[8]=ptex::generateLeaf(lp);
      // 9: 橡树叶 Oak — 卵形带裂, 深绿
      lp.seed=10;lp.hue=90;lp.saturation=0.55f;lp.lightness=0.30f;lp.shape=ptex::LEAF_OVATE;lp.aspectRatio=0.60f;lp.serration=0.35f;lp.veins=7;textures[9]=ptex::generateLeaf(lp);
      // 10: 桦树叶 Birch — 卵形, 黄绿
      lp.seed=11;lp.hue=65;lp.saturation=0.50f;lp.lightness=0.40f;lp.shape=ptex::LEAF_ELLIPTIC;lp.aspectRatio=0.65f;lp.serration=0.2f;lp.veins=6;textures[10]=ptex::generateLeaf(lp);
    }
    // === 12种花瓣 (TEX_PETAL_BASE=11..22) ===
    { ptex::PetalParams pp; pp.width=128; pp.height=128;
      // 0: 玫瑰 Rose — 尖形, 深红
      pp.seed=1;pp.shape=ptex::PETAL_POINTED;pp.hue1=350;pp.hue2=340;pp.saturation=0.92f;pp.lightness=0.45f;pp.curl=0.35f;textures[11]=ptex::generatePetal(pp);
      // 1: 樱花 CherryBlossom — 圆形凹缺, 粉白
      pp.seed=2;pp.shape=ptex::PETAL_NOTCHED;pp.hue1=340;pp.hue2=350;pp.saturation=0.35f;pp.lightness=0.85f;pp.curl=0.15f;textures[12]=ptex::generatePetal(pp);
      // 2: 桃花 Peach — 尖形, 粉红
      pp.seed=3;pp.shape=ptex::PETAL_POINTED;pp.hue1=345;pp.hue2=330;pp.saturation=0.65f;pp.lightness=0.70f;pp.curl=0.20f;textures[13]=ptex::generatePetal(pp);
      // 3: 玉兰花 Magnolia — 匙形大瓣, 白色
      pp.seed=4;pp.shape=ptex::PETAL_SPATULATE;pp.hue1=40;pp.hue2=30;pp.saturation=0.12f;pp.lightness=0.90f;pp.curl=0.25f;textures[14]=ptex::generatePetal(pp);
      // 4: 茉莉花 Jasmine — 圆形小瓣, 纯白
      pp.seed=5;pp.shape=ptex::PETAL_ROUND;pp.hue1=55;pp.hue2=50;pp.saturation=0.10f;pp.lightness=0.92f;pp.curl=0.10f;textures[15]=ptex::generatePetal(pp);
      // 5: 彼岸花 SpiderLily — 披针细长卷曲, 鲜红
      pp.seed=6;pp.shape=ptex::PETAL_LANCEOLATE;pp.hue1=0;pp.hue2=355;pp.saturation=0.95f;pp.lightness=0.50f;pp.curl=0.50f;textures[16]=ptex::generatePetal(pp);
      // 6: 菊花 Chrysanthemum — 披针管状, 金黄
      pp.seed=7;pp.shape=ptex::PETAL_LANCEOLATE;pp.hue1=45;pp.hue2=35;pp.saturation=0.90f;pp.lightness=0.60f;pp.curl=0.30f;textures[17]=ptex::generatePetal(pp);
      // 7: 风信子 Hyacinth — 波浪卷曲, 紫蓝
      pp.seed=8;pp.shape=ptex::PETAL_WAVY;pp.hue1=270;pp.hue2=260;pp.saturation=0.70f;pp.lightness=0.60f;pp.curl=0.35f;textures[18]=ptex::generatePetal(pp);
      // 8: 月见草 EveningPrimrose — 倒卵, 浅黄
      pp.seed=9;pp.shape=ptex::PETAL_OBOVATE;pp.hue1=50;pp.hue2=45;pp.saturation=0.80f;pp.lightness=0.75f;pp.curl=0.15f;textures[19]=ptex::generatePetal(pp);
      // 9: 茶花 Camellia — 圆形大瓣, 深红
      pp.seed=10;pp.shape=ptex::PETAL_ROUND;pp.hue1=0;pp.hue2=350;pp.saturation=0.85f;pp.lightness=0.50f;pp.curl=0.20f;textures[20]=ptex::generatePetal(pp);
      // 10: 梅花 PlumBlossom — 圆形小瓣, 粉白
      pp.seed=11;pp.shape=ptex::PETAL_ROUND;pp.hue1=345;pp.hue2=340;pp.saturation=0.40f;pp.lightness=0.80f;pp.curl=0.10f;textures[21]=ptex::generatePetal(pp);
      // 11: 腊梅 Wintersweet — 蜡质半透, 蜜黄
      pp.seed=12;pp.shape=ptex::PETAL_SPATULATE;pp.hue1=40;pp.hue2=25;pp.saturation=0.75f;pp.lightness=0.65f;pp.curl=0.25f;textures[22]=ptex::generatePetal(pp);
    }
    dbgPrint("[ptex] generateAll: leaves+petals done\n"); fflush(stderr);
    // === 10种蒲公英 (TEX_DAND_BASE=23..32) ===
    for(int i=0;i<10;i++) textures[TEX_DAND_BASE+i]=ptex::generateDandelionVariant(i,baseSeed);
    dbgPrint("[ptex] generateAll: dandelion done\n"); fflush(stderr);
    // === 10种纸片 (TEX_PAPER_BASE=33..42) ===
    // 一半光滑纯色(报纸/杂志/色纸), 一半有纤维/做旧效果
    { ptex::PaperParams pa; pa.width=128; pa.height=128;
      // 0: 白纸 — 纯色光滑
      pa.seed=1;pa.hue=0;pa.saturation=0.02f;pa.lightness=0.92f;pa.fiberDensity=2;textures[TEX_PAPER_BASE+0]=ptex::generatePaper(pa);
      // 1: 黄纸 — 纯色光滑
      pa.seed=2;pa.hue=50;pa.saturation=0.5f;pa.lightness=0.75f;pa.fiberDensity=3;textures[TEX_PAPER_BASE+1]=ptex::generatePaper(pa);
      // 2: 蓝纸 — 纯色光滑
      pa.seed=3;pa.hue=220;pa.saturation=0.4f;pa.lightness=0.65f;pa.fiberDensity=3;textures[TEX_PAPER_BASE+2]=ptex::generatePaper(pa);
      // 3: 红纸 — 纯色光滑
      pa.seed=4;pa.hue=10;pa.saturation=0.5f;pa.lightness=0.55f;pa.fiberDensity=3;textures[TEX_PAPER_BASE+3]=ptex::generatePaper(pa);
      // 4: 浅蓝纸 — 纯色光滑
      pa.seed=5;pa.hue=210;pa.saturation=0.15f;pa.lightness=0.82f;pa.fiberDensity=4;textures[TEX_PAPER_BASE+4]=ptex::generatePaper(pa);
      // 5: 报纸 — 有纤维+文字斑点
      pa.seed=6;pa.hue=40;pa.saturation=0.08f;pa.lightness=0.85f;pa.fiberDensity=30;textures[TEX_PAPER_BASE+5]=ptex::generatePaper(pa);
      // 6: 牛皮纸 — 粗糙纤维
      pa.seed=7;pa.hue=30;pa.saturation=0.25f;pa.lightness=0.65f;pa.fiberDensity=40;textures[TEX_PAPER_BASE+6]=ptex::generatePaper(pa);
      // 7: 旧纸 — 做旧泛黄
      pa.seed=8;pa.hue=35;pa.saturation=0.15f;pa.lightness=0.70f;pa.fiberDensity=25;textures[TEX_PAPER_BASE+7]=ptex::generatePaper(pa);
      // 8: 绿纸 — 纯色光滑
      pa.seed=9;pa.hue=120;pa.saturation=0.3f;pa.lightness=0.55f;pa.fiberDensity=3;textures[TEX_PAPER_BASE+8]=ptex::generatePaper(pa);
      // 9: 紫色包装纸
      pa.seed=10;pa.hue=280;pa.saturation=0.2f;pa.lightness=0.60f;pa.fiberDensity=15;textures[TEX_PAPER_BASE+9]=ptex::generatePaper(pa);
    }
    // === 10种火星 (TEX_SPARK_BASE) ===
    for(int i=0;i<10;i++) textures[TEX_SPARK_BASE+i]=ptex::generateSparkVariant(i,baseSeed);
    dbgPrint("[ptex] generateAll: spark done\n"); fflush(stderr);
    // === 10种萤火虫 (TEX_FLY_BASE) ===
    for(int i=0;i<10;i++) textures[TEX_FLY_BASE+i]=ptex::generateFireflyVariant(i,baseSeed);
    dbgPrint("[ptex] generateAll: firefly done\n"); fflush(stderr);
    // === 10种雪花 (TEX_SNOW_BASE) ===
    for(int i=0;i<10;i++) textures[TEX_SNOW_BASE+i]=ptex::generateSnowflakeVariant(i,baseSeed);
    dbgPrint("[ptex] generateAll: snow done\n"); fflush(stderr);
    // === 10种雨滴 (TEX_RAIN_BASE) ===
    for(int i=0;i<10;i++) textures[TEX_RAIN_BASE+i]=ptex::generateRainVariant(i,baseSeed);
    dbgPrint("[ptex] generateAll: rain done\n"); fflush(stderr);
    // === 10种冰雹 (TEX_HAIL_BASE) ===
    for(int i=0;i<10;i++) textures[TEX_HAIL_BASE+i]=ptex::generateHailVariant(i,baseSeed);
    dbgPrint("[ptex] generateAll: hail done\n"); fflush(stderr);
    // === 10种闪电 (TEX_LIGHT_BASE) ===
    for(int i=0;i<10;i++){ ptex::LightningParams lp; lp.width=64; lp.height=128; lp.seed=baseSeed+i*7; lp.jaggedness=0.4f+i*0.08f; lp.branches=2+i; lp.glowWidth=2.0f+i*0.3f; textures[TEX_LIGHT_BASE+i]=ptex::generateLightning(lp); }
    // === 10种火焰 (TEX_FIRE_BASE) ===
    for(int i=0;i<10;i++){ ptex::FireParams fp; fp.width=256; fp.height=384; fp.seed=baseSeed+i*11; fp.intensity=0.85f+i*0.03f; fp.turbulenceScale=3.0f+i*0.3f; textures[TEX_FIRE_BASE+i]=ptex::generateFire(fp); }
    // === 10种蒸汽 (TEX_STEAM_BASE) ===
    for(int i=0;i<10;i++){ ptex::SteamParams sp; sp.width=256; sp.height=256; sp.seed=baseSeed+i*13; sp.softness=0.6f+i*0.03f; sp.billowScale=2.5f+i*0.3f; textures[TEX_STEAM_BASE+i]=ptex::generateSteam(sp); }
    // === 10种烟雾 (TEX_SMOKE_BASE) ===
    for(int i=0;i<10;i++) textures[TEX_SMOKE_BASE+i]=ptex::generateSmokeVariant(i,baseSeed);
    // === 10种烟花 (TEX_FW_BASE) ===
    for(int i=0;i<10;i++) textures[TEX_FW_BASE+i]=ptex::generateFireworkVariant(i,baseSeed);
    // === 静态效果贴图 (140..145) ===
    { ptex::LaserParams lp; lp.width=32; lp.height=128; textures[TEX_LASER]=ptex::generateLaser(lp); }
    { ptex::InkParams ip; ip.width=128; ip.height=128; textures[TEX_INK]=ptex::generateInk(ip); }
    { ptex::WaterParams wp; wp.width=128; wp.height=128; textures[TEX_WATER]=ptex::generateWater(wp); }
    { ptex::FrostedGlassParams fp; fp.width=128; fp.height=128; textures[TEX_FROST]=ptex::generateFrostedGlass(fp); }
    { ptex::CrackParams cp; cp.width=128; cp.height=128; textures[TEX_CRACK]=ptex::generateCrack(cp); }
    textures[TEX_PERLIN]=ptex::generatePerlin(128,128,42,4.0f,5);
    dbgPrint("[ptex] generateAll: all textures generated, building atlas...\n"); fflush(stderr);

    // 构建2D图集
    atlas_ = ptex::TextureAtlas::build(textures, TEX_COUNT, 2);

    // 诊断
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
        if (maxA == 0 || (i >= 40 && i < 60) || (i >= 90 && i < 146))
            dbgPrint("[particle_tex] slot=%d atlas(%d,%d %dx%d) alphaNonZero=%d/%d maxA=%d\n",
                     i, e.x, e.y, e.w, e.h, nonZero, total, maxA);
    }

    // 构建紧凑UV数组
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

void ParticleTextureManager::shutdown() {
    if (atlasTexture_) {
        glDeleteTextures(1, &atlasTexture_);
        atlasTexture_ = 0;
    }
    initialized_ = false;
}

const uint8_t* ParticleTextureManager::getSlotPixels(int slot, int& w, int& h, int& stride) const {
    if (slot < 0 || slot >= (int)atlas_.entries.size()) return nullptr;
    const auto& e = atlas_.entries[slot];
    w = e.w; h = e.h;
    stride = atlas_.texture.width; // atlas行宽, 用于跨行寻址
    return atlas_.texture.pixel(e.x, e.y);
}

void ParticleTextureManager::regenerateSlot(int slot) {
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
    static const char* typePrefix[] = {
        "Leaf","Petal","Dand","Paper","Spark","Fly","Snow","Rain","Hail","Light",
        "Fire","Steam","Smoke","FW"
    };
    static const char* extraNames[] = {
        "Laser","Ink","Water","Frost","Crack","Perlin"
    };
    for (size_t i = 0; i < atlas_.entries.size(); i++) {
        const auto& e = atlas_.entries[i];
        std::vector<uint8_t> subData((size_t)e.w * e.h * 4);
        for (int y = 0; y < e.h; y++) {
            memcpy(&subData[(size_t)y * e.w * 4],
                   atlas_.texture.pixel(e.x, e.y + y),
                   (size_t)e.w * 4);
        }
        char name[64];
        if (i < (size_t)TEX_LEAF_BASE + TEX_LEAF_COUNT) {
            snprintf(name, sizeof(name), "Leaf_%03zd", i);
        } else if (i < (size_t)TEX_PETAL_BASE + TEX_PETAL_COUNT) {
            snprintf(name, sizeof(name), "Petal_%03zd", i);
        } else if (i < (size_t)TEX_DAND_BASE + 10) {
            snprintf(name, sizeof(name), "Dand_%03zd", i);
        } else if (i < (size_t)TEX_PAPER_BASE + 10) {
            snprintf(name, sizeof(name), "Paper_%03zd", i);
        } else if (i < (size_t)TEX_SPARK_BASE + 10) {
            snprintf(name, sizeof(name), "Spark_%03zd", i);
        } else if (i < (size_t)TEX_FLY_BASE + 10) {
            snprintf(name, sizeof(name), "Fly_%03zd", i);
        } else if (i < (size_t)TEX_SNOW_BASE + 10) {
            snprintf(name, sizeof(name), "Snow_%03zd", i);
        } else if (i < (size_t)TEX_RAIN_BASE + 10) {
            snprintf(name, sizeof(name), "Rain_%03zd", i);
        } else if (i < (size_t)TEX_HAIL_BASE + 10) {
            snprintf(name, sizeof(name), "Hail_%03zd", i);
        } else if (i < (size_t)TEX_LIGHT_BASE + 10) {
            snprintf(name, sizeof(name), "Light_%03zd", i);
        } else if (i < (size_t)TEX_FIRE_BASE + 10) {
            snprintf(name, sizeof(name), "Fire_%03zd", i);
        } else if (i < (size_t)TEX_STEAM_BASE + 10) {
            snprintf(name, sizeof(name), "Steam_%03zd", i);
        } else if (i < (size_t)TEX_SMOKE_BASE + 10) {
            snprintf(name, sizeof(name), "Smoke_%03zd", i);
        } else if (i < (size_t)TEX_FW_BASE + 10) {
            snprintf(name, sizeof(name), "FW_%03zd", i);
        } else {
            static const char* extraNames[] = {"Laser","Ink","Water","Frost","Crack","Perlin"};
            int ei = (int)(i - TEX_LASER);
            snprintf(name, sizeof(name), "%s", ei >= 0 && ei < 6 ? extraNames[ei] : "Unknown");
        }
        char path[512];
        snprintf(path, sizeof(path), "%s\\tex_%03zd_%s.png", dir, i, name);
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
