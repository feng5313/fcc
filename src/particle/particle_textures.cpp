// ============================================================================
// particle_textures.cpp — 粒子系统纹理管理器实现
// ============================================================================
#include "particle_textures.h"
#include "noise_engine.h"
#include "insect_config.h"
#include "log.h"

#include <cstdlib>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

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
const VariantName g_leafNames[10] = {
    {u8"柳叶","Willow"}, {u8"枫叶","Maple"},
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
const VariantName g_snowNames[10] = {
    {u8"枝状晶","Dendrite"}, {u8"扇形板","SectorPlate"},
    {u8"针柱晶","Needle"}, {u8"星状板","StellarPlate"},
    {u8"卡通星","CartoonStar"}, {u8"蓬松雪","Fluffy"},
    {u8"几何晶","Geometric"}, {u8"符文晶","RuneCrystal"},
    {u8"螺旋冰","SpiralIce"}, {u8"棱光莲","PrismLotus"}
};
const VariantName g_steamNames[10] = {
    {u8"水蒸气01","Steam01"}, {u8"水蒸气02","Steam02"},
    {u8"毒气01","Toxic01"}, {u8"毒气02","Toxic02"},
    {u8"水汽白云","VaporCloud"}, {u8"棉花白云","CottonCloud"},
    {u8"乌云01","DarkCloud01"}, {u8"乌云02","DarkCloud02"},
    {u8"雾气01","Mist01"}, {u8"雾气02","Mist02"}
};
const VariantName g_smokeNames[10] = {
    {u8"黑烟01","BlackSmoke01"}, {u8"黑烟02","BlackSmoke02"},
    {u8"灰烟01","GreySmoke01"}, {u8"灰烟02","GreySmoke02"},
    {u8"白烟01","WhiteSmoke01"}, {u8"白烟02","WhiteSmoke02"},
    {u8"油烟","OilSmoke"}, {u8"焦烟","BurnSmoke"},
    {u8"毒烟","ToxicSmoke"}, {u8"火山烟","VolcanoSmoke"}
};
const VariantName g_hailNames[10] = {
    {u8"圆砾","Round"}, {u8"扁盘","Disk"}, {u8"六棱","Hex"},
    {u8"菱晶","Diamond"}, {u8"粗砾","Cluster"}, {u8"细霰","Graupel"},
    {u8"巨块","Chunk"}, {u8"纺锤","Spindle"}, {u8"切面","Facet"}, {u8"双晶","Twin"}
};
const VariantName g_lightningNames[10] = {
    {u8"云地直闪","CloudGround"}, {u8"分叉云地","ForkedCG"},
    {u8"云间横闪","CloudCloud"}, {u8"珠闪","Bead"},
    {u8"面闪","Sheet"}, {u8"紫电","Purple"},
    {u8"青电","Cyan"}, {u8"球闪","Ball"},
    {u8"多回击","MultiStroke"}, {u8"蛛网闪","Spider"}
};
const VariantName g_fireNames[10] = {
    {u8"篝火","Campfire"}, {u8"火炬","Torch"}, {u8"炉火","Furnace"},
    {u8"野火","Wildfire"}, {u8"蓝焰气","BlueGas"}, {u8"绿磷火","GreenPhos"},
    {u8"白热核","WhiteHot"}, {u8"余烬","Embers"}, {u8"喷射火舌","Jet"}, {u8"地火丛","Ground"}
};
const VariantName g_fireworkNames[10] = {
    // seed: 0球 1半球闪 2盘旋 3彩闪 4满天星 5盘龙升天 6大椰树; 贴图同为十字星
    {u8"金球绽放","GoldSphere"},     // 0 seed0 斐波那契球
    {u8"闪烁半球","FlashHemi"},      // 1 seed1 半球+尺寸闪
    {u8"盘旋喷泉","SpiralFountain"}, // 2 seed2 盘旋下落
    {u8"彩闪绽放","ColorFlash"},     // 3 seed3 闪烁+彩 crackle
    {u8"大椰树","PalmTree"},         // 4 seed6 主体色普通拖尾+绿伞形开爆+零速橙crackle
    {u8"满天星","StarrySky"},        // 5 seed4 碎密全向小星
    {u8"橙盘旋","OrangeSpiral"},     // 6 seed2
    {u8"盘龙升天","DragonRise"},     // 7 seed5 螺旋升顶+跟随长尾迹(无升空/无开爆)
    {u8"蓝球绽放","BlueSphere"},     // 8 seed0
    {u8"黄闪半球","YellowHemi"}      // 9 seed1
};

const VariantName g_insectNames[10] = {
    {u8"闪蝶","Morpho"},        // 0 大闪蝶 — 金属蓝
    {u8"凤蝶","Swallowtail"},   // 1 凤蝶 — 黑底黄纹+尾突
    {u8"粉蝶","Cabbage"},       // 2 粉蝶 — 白/淡黄
    {u8"斑蝶","Monarch"},       // 3 斑蝶 — 橙底黑脉
    {u8"蜜蜂","Honeybee"},      // 4 蜜蜂 — 棕黄条纹
    {u8"甲虫","Beetle"},        // 5 甲虫 — 金属鞘翅
    {u8"蜻蜓","Dragonfly"},     // 6 蜻蜓 — 透明长翅
    {u8"豆娘","Damselfly"},     // 7 豆娘 — 细窄折叠翅
    {u8"炫彩蝶","GlowWing"},    // 8 虚幻: 炫彩发光蝶
    {u8"小精灵","Pixie"}        // 9 虚幻: 小精灵 + 发光粉末
};

void getInsectClassicColor(int variantIndex, float& hue, float& sat, float& lit) {
    // 从 insects.ini 读取默认颜色
    auto& ic = particles::InsectConfigManager::instance().get(variantIndex);
    // color_enabled=false → hue=-1 哨兵 → GPU使用贴图原始色(vAtlasColor=1)
    // 这对凤蝶/粉蝶/斑蝶(variant 1/2/3)尤其关键: 它们共用mega-texture, 需要直通模式
    if (!ic.colorEnabled) {
        hue = -1.0f; sat = 1.0f; lit = 1.0f; return;
    }
    hue = ic.colorHue;
    sat = ic.colorSat;
    lit = ic.colorLit;
}

// 宽/长 — 对照真实花瓣: 玉兰窄卵≈0.42, 腊梅圆卵≈0.82, 彼岸花极窄等
static const float kPetalAspect[12] = {
    1.05f, // 0 玫瑰 — 宽扇近方
    0.78f, // 1 樱花 — 与桃花同形(倒卵)
    0.78f, // 2 桃花 — 倒卵
    0.42f, // 3 玉兰 — 窄卵形 (大瓣)
    0.88f, // 4 茉莉 — 近圆小瓣
    0.18f, // 5 彼岸花 — 细长
    0.22f, // 6 菊花 — 条瓣
    0.48f, // 7 风信子 — 略长卵
    0.68f, // 8 月见草 — 倒卵
    1.05f, // 9 茶花 — 与玫瑰同比例
    0.95f, // 10 梅花 — 略瘦心形
    0.82f  // 11 腊梅 — 圆卵形 (小瓣)
};
// 相对真实大小 (长度/展幅量级): 玉兰大、腊梅/茉莉小
static const float kPetalSizeScale[12] = {
    0.736f, // 玫瑰
    0.65f, // 樱花
    0.78f, // 桃花
    1.344f, // 玉兰 — 原2.10再缩小36%
    0.42f, // 茉莉 — 小
    1.55f, // 彼岸花
    0.95f, // 菊花
    0.52f, // 风信子
    0.85f, // 月见草
    0.736f, // 茶花 — 与玫瑰同大
    0.55f, // 梅花
    0.40f  // 腊梅 — 小
};

float getPetalAspect(int variantIndex) {
    if (variantIndex < 0 || variantIndex >= 12) return 0.75f;
    return kPetalAspect[variantIndex];
}
float getPetalSizeScale(int variantIndex) {
    if (variantIndex < 0 || variantIndex >= 12) return 1.0f;
    return kPetalSizeScale[variantIndex];
}

static void fillPetalParams(int i, ptex::PetalParams& pp) {
    pp.width = 128; pp.height = 128;
    pp.seed = i + 1;
    pp.aspectRatio = getPetalAspect(i);
    // 经典默认色: 玫瑰红 / 樱花白粉 / 玉兰白 / 腊梅黄 …
    switch (i) {
    case 0: // 玫瑰 — 深红柔过渡 (整体加深30%, 无红边框)
        pp.shape=ptex::PETAL_POINTED; pp.hue1=355; pp.hue2=350; pp.saturation=0.78f; pp.lightness=0.36f; pp.curl=0.35f; break;
    case 1: // 樱花 — 中心=白与桃粉中间色, 边缘=桃花粉
        pp.shape=ptex::PETAL_OBOVATE; pp.hue1=348; pp.hue2=345; pp.saturation=0.45f; pp.lightness=0.84f; pp.curl=0.18f; break;
    case 2: // 桃花 — 桃红
        pp.shape=ptex::PETAL_OBOVATE; pp.hue1=348; pp.hue2=340; pp.saturation=0.58f; pp.lightness=0.74f; pp.curl=0.18f; break;
    case 3: // 玉兰 — 乳白/纯白
        pp.shape=ptex::PETAL_SPATULATE; pp.hue1=50; pp.hue2=45; pp.saturation=0.04f; pp.lightness=0.95f; pp.curl=0.18f; break;
    case 4: // 茉莉 — 纯白
        pp.shape=ptex::PETAL_ROUND; pp.hue1=55; pp.hue2=50; pp.saturation=0.03f; pp.lightness=0.96f; pp.curl=0.08f; break;
    case 5: // 彼岸花 — 鲜红
        pp.shape=ptex::PETAL_LANCEOLATE; pp.hue1=358; pp.hue2=2; pp.saturation=0.95f; pp.lightness=0.46f; pp.curl=0.55f; break;
    case 6: // 菊花 — 金黄
        pp.shape=ptex::PETAL_LANCEOLATE; pp.hue1=48; pp.hue2=42; pp.saturation=0.92f; pp.lightness=0.56f; pp.curl=0.25f; break;
    case 7: // 风信子 — 紫蓝
        pp.shape=ptex::PETAL_WAVY; pp.hue1=268; pp.hue2=255; pp.saturation=0.72f; pp.lightness=0.52f; pp.curl=0.40f; break;
    case 8: // 月见草 — 浅黄
        pp.shape=ptex::PETAL_OBOVATE; pp.hue1=52; pp.hue2=48; pp.saturation=0.78f; pp.lightness=0.74f; pp.curl=0.12f; break;
    case 9: // 茶花 — 中心粉、边缘白 (贴图内渐变; sat/lit作粒子色调基准)
        pp.shape=ptex::PETAL_OBOVATE; pp.hue1=345; pp.hue2=350; pp.saturation=0.62f; pp.lightness=0.72f; pp.curl=0.18f; break;
    case 10: // 梅花 — 梅粉 (独立瘦心形+浅V, 非樱花)
        pp.shape=ptex::PETAL_FRILLED; pp.hue1=342; pp.hue2=348; pp.saturation=0.42f; pp.lightness=0.78f; pp.curl=0.10f; break;
    case 11: // 腊梅 — 腊梅黄/蜜黄
        pp.shape=ptex::PETAL_OBOVATE; pp.hue1=46; pp.hue2=40; pp.saturation=0.88f; pp.lightness=0.58f; pp.curl=0.12f; break;
    default: break;
    }
}

// UI调色板: 切换花瓣变体时用的经典色 (hue, sat, lit)
void getPetalClassicColor(int variantIndex, float& hue, float& sat, float& lit) {
    // 与贴图经典色同系
    static const float cols[12][3] = {
        {355.f, 0.78f, 0.36f}, // 玫瑰红 (加深+柔边)
        {348.f, 0.45f, 0.84f}, // 樱花 中间粉
        {345.f, 0.58f, 0.74f}, // 桃红
        { 50.f, 0.04f, 0.95f}, // 玉兰白
        { 55.f, 0.03f, 0.96f}, // 茉莉白
        {358.f, 0.95f, 0.46f}, // 彼岸鲜红
        { 46.f, 0.92f, 0.56f}, // 菊金黄
        {265.f, 0.72f, 0.52f}, // 风信子紫
        { 50.f, 0.78f, 0.74f}, // 月见草浅黄
        {345.f, 0.62f, 0.72f}, // 茶花 中粉边白 (UI勿用过白, 否则乘色冲掉粉核)
        {345.f, 0.42f, 0.78f}, // 梅粉
        { 44.f, 0.88f, 0.58f}, // 腊梅黄
    };
    int i = (variantIndex < 0 || variantIndex >= 12) ? 0 : variantIndex;
    hue = cols[i][0]; sat = cols[i][1]; lit = cols[i][2];
}

void getSteamClassicColor(int variantIndex, float& hue, float& sat, float& lit) {
    switch (std::clamp(variantIndex, 0, 9)) {
    case 0: hue=200.f; sat=0.01f; lit=0.96f; break; // 水蒸气01 洁白细汽
    case 1: hue=40.f;  sat=0.02f; lit=0.96f; break; // 水蒸气02 暖白团汽
    case 2: hue=95.f;  sat=0.75f; lit=0.48f; break; // 毒气01 黄绿
    case 3: hue=285.f; sat=0.55f; lit=0.42f; break; // 毒气02 紫雾
    case 4: hue=0.f;   sat=0.00f; lit=0.96f; break; // 水汽白云 洁白
    case 5: hue=210.f; sat=0.02f; lit=0.95f; break; // 白云02 微蓝白
    case 6: hue=220.f; sat=0.08f; lit=0.28f; break; // 乌云01 暴雨灰
    case 7: hue=230.f; sat=0.12f; lit=0.22f; break; // 乌云02 铅灰
    case 8: hue=200.f; sat=0.02f; lit=0.96f; break; // 雾气01 晨雾
    default:hue=210.f; sat=0.03f; lit=0.96f; break; // 雾气02 冷雾
    }
}

void getSmokeClassicColor(int variantIndex, float& hue, float& sat, float& lit) {
    switch (std::clamp(variantIndex, 0, 9)) {
    case 0: hue=25.f;  sat=0.10f; lit=0.12f; break; // 黑烟01
    case 1: hue=20.f;  sat=0.08f; lit=0.08f; break; // 黑烟02 更浓
    case 2: hue=0.f;   sat=0.02f; lit=0.42f; break; // 灰烟01
    case 3: hue=210.f; sat=0.06f; lit=0.38f; break; // 灰烟02 冷灰
    case 4: hue=40.f;  sat=0.04f; lit=0.78f; break; // 白烟01
    case 5: hue=0.f;   sat=0.02f; lit=0.85f; break; // 白烟02 更淡
    case 6: hue=30.f;  sat=0.45f; lit=0.28f; break; // 油烟 褐
    case 7: hue=22.f;  sat=0.55f; lit=0.32f; break; // 焦烟 橙棕
    case 8: hue=100.f; sat=0.55f; lit=0.35f; break; // 毒烟 绿
    default:hue=15.f;  sat=0.40f; lit=0.22f; break; // 火山烟
    }
}

// 指定模型时取色器初值 — 与发射随机色表同源 (真实烟花化学色)
void getFireworkClassicColor(int variantIndex, float& hue, float& sat, float& lit) {
    // 饱和度拉满=S=1; L=0.5 色度最大 (非抬亮冲白)
    switch (std::clamp(variantIndex, 0, 9)) {
    case 0: hue=48.f;  sat=1.00f; lit=0.50f; break; // 金
    case 1: hue=8.f;   sat=1.00f; lit=0.50f; break; // 锶红
    case 2: hue=215.f; sat=1.00f; lit=0.50f; break; // 铜蓝
    case 3: hue=290.f; sat=1.00f; lit=0.50f; break; // 紫
    case 4: hue=128.f; sat=1.00f; lit=0.50f; break; // 大椰树 钡绿主体
    case 5: hue=55.f;  sat=1.00f; lit=0.50f; break; // 满天星 默认可自定义半黄 (另一半白在 crackle)
    case 6: hue=28.f;  sat=1.00f; lit=0.50f; break; // 橙
    case 7: hue=55.f;  sat=1.00f; lit=0.50f; break; // 盘龙升天 纯黄
    case 8: hue=222.f; sat=1.00f; lit=0.50f; break; // 天蓝
    default:hue=55.f;  sat=1.00f; lit=0.50f; break; // 钠黄
    }
}

void getParticleClassicColor(ParticleType type, float& hue, float& sat, float& lit) {
    // 经典默认色 — 水/雪/电为近中性白, 禁止错误的“冰蓝”默认
    switch (type) {
    case ParticleType::Dandelion: hue=48.f;  sat=0.22f; lit=0.92f; break; // 奶油白绒
    case ParticleType::Paper:     hue=42.f;  sat=0.12f; lit=0.88f; break; // 暖米纸色
    case ParticleType::Spark:     hue=38.f;  sat=0.95f; lit=0.72f; break; // 炽热橙黄
    case ParticleType::Firefly:   hue=52.f;  sat=0.95f; lit=0.78f; break; // 暖黄荧光 (非青绿/蓝)
    case ParticleType::Snow:      hue=0.f;   sat=0.00f; lit=0.98f; break; // 纯白雪
    case ParticleType::Rain:      hue=0.f;   sat=0.04f; lit=0.88f; break; // 近无色水
    case ParticleType::Hail:      hue=0.f;   sat=0.03f; lit=0.93f; break; // 白冰
    case ParticleType::Lightning: hue=45.f;  sat=0.10f; lit=0.98f; break; // 暖白电弧 (非蓝)
    case ParticleType::Fire:      hue=22.f;  sat=0.95f; lit=0.55f; break; // 深橙焰
    case ParticleType::Steam:     hue=200.f; sat=0.02f; lit=0.96f; break; // 默认洁白水蒸气
    case ParticleType::Smoke:     hue=25.f;  sat=0.08f; lit=0.22f; break; // 暖灰烟
    case ParticleType::Firework:  hue=8.f;   sat=1.00f; lit=0.50f; break; // 纯红 (S满 L峰)
    case ParticleType::Splash:    hue=195.f; sat=0.22f; lit=0.55f; break; // 玻璃青水体
    case ParticleType::Ripple:    hue=200.f; sat=0.20f; lit=0.52f; break; // 玻璃青水波
    case ParticleType::Leaf:      hue=90.f;  sat=0.70f; lit=0.45f; break;
    case ParticleType::Petal:     hue=340.f; sat=0.80f; lit=0.70f; break;
    default:                      hue=0.f;   sat=0.50f; lit=0.50f; break;
    }
}

bool ParticleTextureManager::init() {
    if (initialized_) return true;
    // 只计算atlas布局 + 预分配GPU纹理, 不生成像素
    // 像素在ensureSlots()中按需生成, 或从cache加载
    computeLayout();

    // 优先加载预生成的atlas cache (避免运行时逐slot生成)
    // cache路径: exe目录/particle_atlas.cache
    // 构建模式(--gen-shader-cache/--shader_cache/--dump-atlas): 自动删除旧cache, 强制重新生成
    {
        bool forceRegen = false;
        for (int i = 1; i < __argc; i++) {
            if (__argv[i] && (!strcmp(__argv[i], "--gen-shader-cache") ||
                              !strcmp(__argv[i], "--shader_cache") ||
                              !strcmp(__argv[i], "--dump-atlas"))) {
                forceRegen = true; break;
            }
        }
        char exePath[MAX_PATH];
        if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
            char* slash = strrchr(exePath, '\\');
            if (slash) {
                *slash = '\0';
                std::string cacheDir = std::string(exePath) + "\\.cache";
                CreateDirectoryA(cacheDir.c_str(), nullptr);
                std::string cachePath = cacheDir + "\\particle_atlas.cache";
                if (forceRegen) {
                    // 构建模式: 物理删除旧cache文件, 强制全量重新生成
                    std::remove(cachePath.c_str());
                    dbgPrint("[ptex] 构建模式: 删除旧atlas cache, 强制重新生成\n");
                } else if (loadAtlasCache(cachePath.c_str())) {
                    dbgPrint("[ptex] Atlas cache加载成功, 跳过运行时纹理生成\n");
                } else {
                    dbgPrint("[ptex] 无Atlas cache (%s), 将按需生成\n", cachePath.c_str());
                }
            }
        }
    }

    initialized_ = true;
    return layoutReady_;
}

// ============================================================================
// computeLayout — 只计算atlas布局, 不生成像素数据
// 所有贴图尺寸是固定常量, 不需要实际生成即可计算UV
// ============================================================================
static struct { int w, h; } s_slotDims[TEX_COUNT];

static void initSlotDims() {
    memset(s_slotDims, 0, sizeof(s_slotDims)); // 默认0x0(不放入atlas)
    // 树叶/花瓣: 128x128 (风主指示#5564)
    for (int i = 0; i < TEX_LEAF_COUNT; i++) s_slotDims[TEX_LEAF_BASE + i] = {128, 128};
    for (int i = 0; i < TEX_PETAL_COUNT; i++) s_slotDims[TEX_PETAL_BASE + i] = {128, 128};
    // 蒲公英: 128x128 (风主指示加回atlas)
    for (int i = 0; i < 10; i++) s_slotDims[TEX_DAND_BASE + i] = {128, 128};
    // 纸片: 128x128
    for (int i = 0; i < 10; i++) s_slotDims[TEX_PAPER_BASE + i] = {128, 128};
    // 火星/萤火虫: 各只用1个纹理 (风主指示)
    s_slotDims[TEX_SPARK_BASE + 0] = {128, 128};
    s_slotDims[TEX_FLY_BASE + 0] = {128, 128};
    // 雪花: 64x64 (风主指示)
    for (int i = 0; i < TEX_SNOW_COUNT; i++) s_slotDims[TEX_SNOW_BASE + i] = {64, 64};
    // 雨滴: 各只用1个纹理 (风主指示), 128x128
    s_slotDims[TEX_RAIN_BASE + 0] = {128, 128};
    // 冰雹: 各只用1个纹理 (风主指示), 128x128
    s_slotDims[TEX_HAIL_BASE + 0] = {128, 128};
    // 闪电: 实时生成, 从atlas删除 (风主指示)
    // for LIGHT: 0x0 → 从atlas移除
    // 火焰: 128x128 (所有纹理≤128, 风主指示)
    for (int i = 0; i < 10; i++) s_slotDims[TEX_FIRE_BASE + i] = {128, 128};
    // 蒸汽/烟雾: 体积特效, 从atlas删除 (风主指示)
    // for STEAM: 0x0 → 从atlas移除
    // for SMOKE: 0x0 → 从atlas移除
    // 烟花: 64x64
    for (int i = 0; i < 10; i++) s_slotDims[TEX_FW_BASE + i] = {64, 64};
    // 静态效果: 128x128 (风主指示, 所有纹理≤128)
    s_slotDims[TEX_LASER] = {128, 128};
    s_slotDims[TEX_INK] = {128, 128};
    s_slotDims[TEX_WATER] = {128, 128};
    s_slotDims[TEX_FROST] = {128, 128};
    s_slotDims[TEX_CRACK] = {128, 128};
    // PERLIN: 噪声纹理, 保持256x256
    s_slotDims[TEX_PERLIN] = {256, 256};
    // 昆虫翅膀: variant 0(闪蝶)/2(粉蝶)/3(斑蝶)/8(炫彩蝶)共用variant 1(凤蝶mega-texture)
    for (int i = 0; i < TEX_INSECT_COUNT; i++) {
        if (i == 0 || i == 2 || i == 3 || i == 8) continue; // 共用凤蝶mega-texture
        if (i == 1) s_slotDims[TEX_INSECT_BASE + i] = {256, 512}; // 蝴蝶mega-texture
        else s_slotDims[TEX_INSECT_BASE + i] = {128, 128}; // 程序化昆虫
    }
    // Worley噪音纹理: 供炫彩蝶流光UV动画采样
    s_slotDims[TEX_WORLEY_FLOW] = {128, 128};
}

void ParticleTextureManager::computeLayout() {
    if (layoutReady_) return;
    initSlotDims();

    // 创建dummy textures (只有尺寸, 不分配像素数据) 来计算atlas布局
    ptex::Texture dummyTex[TEX_COUNT];
    for (int i = 0; i < TEX_COUNT; i++) {
        dummyTex[i].width = s_slotDims[i].w;
        dummyTex[i].height = s_slotDims[i].h;
        // data保持为空, TextureAtlas::build会跳过空数据的像素拷贝
    }
    atlas_ = ptex::TextureAtlas::build(dummyTex, TEX_COUNT, 2);

    // 构建UV数组
    atlasUVData_.resize(atlas_.entries.size() * 4);
    for (size_t i = 0; i < atlas_.entries.size(); i++) {
        const auto& e = atlas_.entries[i];
        atlasUVData_[i*4+0] = e.u0;
        atlasUVData_[i*4+1] = e.v0;
        atlasUVData_[i*4+2] = e.u1;
        atlasUVData_[i*4+3] = e.v1;
    }

    // 预分配GPU atlas纹理 (零填充)
    ensureGenMipmap();
    glGenTextures(1, &atlasTexture_);
    glBindTexture(GL_TEXTURE_2D, atlasTexture_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    // 分配atlas纹理内存 (用nullptr避免上传~166MB零数据到GPU)
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8,
                 atlas_.texture.width, atlas_.texture.height, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glBindTexture(GL_TEXTURE_2D, 0);

    layoutReady_ = true;
    dbgPrint("[ptex] computeLayout: atlas %dx%d, %d slots (pixels lazy)\n",
             atlas_.texture.width, atlas_.texture.height, (int)atlas_.entries.size());
}

// ============================================================================
// generateSlotPixels — 生成单个slot的实际像素数据
// 从generateAll()提取, 按slot索引分发到对应的生成函数
// ============================================================================
void ParticleTextureManager::generateSlotPixels(int slot, ptex::Texture& out) {
    if (slot < 0 || slot >= TEX_COUNT) return;
    // 按时间随机化baseSeed, 使每次启动FCC时纹理细节不同
    uint32_t baseSeed = 12345u + (uint32_t)(rand() % 100000);

    // === 10种树叶 (0-9) ===
    if (slot >= TEX_LEAF_BASE && slot < TEX_LEAF_BASE + TEX_LEAF_COUNT) {
        ptex::LeafParams lp; lp.width=128; lp.height=128;
        int i = slot - TEX_LEAF_BASE;
        lp.seed=i+1; lp.aspectRatio=0.5f; lp.serration=0.1f; lp.veins=6;
        switch(i) {
        case 0: lp.hue=98;lp.saturation=0.52f;lp.lightness=0.44f;lp.shape=ptex::LEAF_LANCEOLATE;lp.aspectRatio=0.35f;lp.serration=0.05f;lp.veins=5; break;   // 柳 — 嫩绿
        case 1: lp.hue=8;lp.saturation=0.90f;lp.lightness=0.42f;lp.shape=ptex::LEAF_PALMATE;lp.aspectRatio=1.08f;lp.serration=0.90f;lp.veins=5; break;     // 枫 — 枫叶红
        case 2: lp.hue=128;lp.saturation=0.72f;lp.lightness=0.36f;lp.shape=ptex::LEAF_OBLANCEOLATE;lp.aspectRatio=0.40f;lp.serration=0.0f;lp.veins=9; break; // 竹 — 翠绿
        case 3: lp.hue=75;lp.saturation=0.55f;lp.lightness=0.40f;lp.shape=ptex::LEAF_SYCAMORE;lp.aspectRatio=1.05f;lp.serration=0.90f;lp.veins=5; break;   // 梧桐 — 黄绿
        case 4: lp.hue=115;lp.saturation=0.58f;lp.lightness=0.24f;lp.shape=ptex::LEAF_TRIFOILATE;lp.aspectRatio=1.28f;lp.serration=0.05f;lp.veins=5; break; // 常春藤 — 深绿
        case 5: lp.hue=48;lp.saturation=0.92f;lp.lightness=0.58f;lp.shape=ptex::LEAF_FAN;lp.aspectRatio=1.05f;lp.serration=0.08f;lp.veins=14;lp.veinContrast=0.04f; break; // 银杏 — 金黄
        case 6: lp.hue=108;lp.saturation=0.62f;lp.lightness=0.32f;lp.shape=ptex::LEAF_CORDATE;lp.aspectRatio=1.14f;lp.serration=0.55f;lp.veins=7;lp.veinContrast=0.18f; break; // 桑 — 墨绿
        case 7: lp.hue=102;lp.saturation=0.60f;lp.lightness=0.38f;lp.shape=ptex::LEAF_OVATE;lp.aspectRatio=0.59f;lp.serration=0.40f;lp.veins=8; break;  // 樱桃 — 鲜绿
        case 8: lp.hue=78;lp.saturation=0.50f;lp.lightness=0.34f;lp.shape=ptex::LEAF_OAK;lp.aspectRatio=0.55f;lp.serration=0.20f;lp.veins=8; break;     // 橡树 — 橄榄绿
        case 9: lp.hue=68;lp.saturation=0.52f;lp.lightness=0.46f;lp.shape=ptex::LEAF_ELLIPTIC;lp.aspectRatio=0.65f;lp.serration=0.2f;lp.veins=6; break;  // 桦 — 黄绿
        }
        out = ptex::generateLeaf(lp); return;
    }
    // === 12种花瓣 (10-21) ===
    if (slot >= TEX_PETAL_BASE && slot < TEX_PETAL_BASE + TEX_PETAL_COUNT) {
        ptex::PetalParams pp;
        fillPetalParams(slot - TEX_PETAL_BASE, pp);
        out = ptex::generatePetal(pp); return;
    }
    // 蒲公英: 128x128
    if (slot >= TEX_DAND_BASE && slot < TEX_DAND_BASE + 10) {
        out = ptex::generateDandelionVariant(slot - TEX_DAND_BASE, baseSeed);
        return;
    }
    // === 10种纸片 (33-42) ===
    if (slot >= TEX_PAPER_BASE && slot < TEX_PAPER_BASE + 10) {
        ptex::PaperParams pa; pa.width=128; pa.height=128; pa.seed=slot-TEX_PAPER_BASE+1;
        static const struct { int hue; float sat, lit; int fiber; } paperData[] = {
            {0,0.02f,0.92f,2},{50,0.5f,0.75f,3},{220,0.4f,0.65f,3},{10,0.5f,0.55f,3},
            {210,0.15f,0.82f,4},{40,0.08f,0.85f,30},{30,0.25f,0.65f,40},{35,0.15f,0.70f,25},
            {120,0.3f,0.55f,3},{280,0.2f,0.60f,15}
        };
        int i = slot - TEX_PAPER_BASE;
        pa.hue=paperData[i].hue; pa.saturation=paperData[i].sat; pa.lightness=paperData[i].lit; pa.fiberDensity=paperData[i].fiber;
        out = ptex::generatePaper(pa); return;
    }
    // === 火星: 只用1个纹理 (风主指示) ===
    if (slot == TEX_SPARK_BASE + 0) { out = ptex::generateSparkVariant(0, baseSeed); return; }
    if (slot > TEX_SPARK_BASE && slot < TEX_SPARK_BASE + 10) { return; }
    // === 萤火虫: 只用1个纹理 (风主指示) ===
    if (slot == TEX_FLY_BASE + 0) { out = ptex::generateFireflyVariant(0, baseSeed); return; }
    if (slot > TEX_FLY_BASE && slot < TEX_FLY_BASE + 10) { return; }
    // === 10种雪花 (63-72) ===
    if (slot >= TEX_SNOW_BASE && slot < TEX_SNOW_BASE + 10) { out = ptex::generateSnowflakeVariant(slot-TEX_SNOW_BASE, baseSeed); return; }
    // === 10种雨滴 (73-82) ===
    // === 雨滴: 只用1个纹理 (风主指示) ===
    if (slot == TEX_RAIN_BASE + 0) { out = ptex::generateRainVariant(0, baseSeed); return; }
    if (slot > TEX_RAIN_BASE && slot < TEX_RAIN_BASE + 10) { return; }
    // === 冰雹: 只用1个纹理 (风主指示) ===
    if (slot == TEX_HAIL_BASE + 0) { out = ptex::generateHailVariant(0, baseSeed); return; }
    if (slot > TEX_HAIL_BASE && slot < TEX_HAIL_BASE + 10) { return; }
    // 闪电: 实时生成, 不放入atlas (风主指示)
    if (slot >= TEX_LIGHT_BASE && slot < TEX_LIGHT_BASE + 10) { return; }
    // === 10种火焰 (103-112) ===
    if (slot >= TEX_FIRE_BASE && slot < TEX_FIRE_BASE + 10) {
        int i=slot-TEX_FIRE_BASE; ptex::FireParams fp; fp.width=128; fp.height=128; fp.seed=baseSeed+i*11; fp.intensity=0.85f+i*0.03f; fp.turbulenceScale=3.0f+i*0.3f;
        out = ptex::generateFire(fp); return;
    }
    // 蒸汽/烟雾: 体积特效, 不放入atlas (风主指示)
    if (slot >= TEX_STEAM_BASE && slot < TEX_STEAM_BASE + 10) { return; }
    if (slot >= TEX_SMOKE_BASE && slot < TEX_SMOKE_BASE + 10) { return; }
    // === 10种烟花 (133-142) ===
    if (slot >= TEX_FW_BASE && slot < TEX_FW_BASE + 10) { out = ptex::generateFireworkVariant(slot-TEX_FW_BASE, baseSeed); return; }
    // === 静态效果 (143-148) ===
    switch(slot) {
    case TEX_LASER: { ptex::LaserParams lp; lp.width=128; lp.height=128; out=ptex::generateLaser(lp); return; }
    case TEX_INK: { ptex::InkParams ip; ip.width=128; ip.height=128; out=ptex::generateInk(ip); return; }
    case TEX_WATER: { ptex::WaterParams wp; wp.width=128; wp.height=128; out=ptex::generateWater(wp); return; }
    case TEX_FROST: { ptex::FrostedGlassParams fp; fp.width=128; fp.height=128; out=ptex::generateFrostedGlass(fp); return; }
    case TEX_CRACK: { ptex::CrackParams cp; cp.width=128; cp.height=128; out=ptex::generateCrack(cp); return; }
    case TEX_PERLIN: out=ptex::generatePerlin(256,256,baseSeed,4.0f,5); return;
    }
    // === 10种昆虫 (148-157) ===
    if (slot >= TEX_INSECT_BASE && slot < TEX_INSECT_BASE + TEX_INSECT_COUNT) {
        // variant 0(闪蝶)/2(粉蝶)/3(斑蝶)/8(炫彩蝶)共用凤蝶mega-texture(slot 149)
        // shader中已重定向采样到slot 149, 这些slot不生成纹理
        int vi = slot - TEX_INSECT_BASE;
        if (vi == 0 || vi == 2 || vi == 3 || vi == 8) { return; }
        out = ptex::generateInsectVariant(vi, baseSeed); return;
    }
    // === Worley流光噪音纹理 ===
    if (slot == TEX_WORLEY_FLOW) {
        out = ptex::generateWorleyFlow(128, 128); return;
    }
}

// ============================================================================
// uploadSlotToGPU — 将单个slot的像素上传到atlas纹理的对应位置
// ============================================================================
void ParticleTextureManager::uploadSlotToGPU(int slot, const ptex::Texture& tex) {
    if (slot < 0 || slot >= (int)atlas_.entries.size()) return;
    const auto& e = atlas_.entries[slot];
    // 拷贝像素到atlas CPU缓冲
    for (int y = 0; y < tex.height; y++) {
        memcpy(atlas_.texture.pixel(e.x, e.y + y), tex.pixel(0, y), tex.width * 4);
    }
    // 上传到GPU
    glBindTexture(GL_TEXTURE_2D, atlasTexture_);
    glTexSubImage2D(GL_TEXTURE_2D, 0, e.x, e.y, tex.width, tex.height,
                    GL_RGBA, GL_UNSIGNED_BYTE, tex.data.data());
    glBindTexture(GL_TEXTURE_2D, 0);
}

// ============================================================================
// 异步纹理生成 — 后台worker线程
// ============================================================================
void ParticleTextureManager::startWorker() {
    if (workerStarted_) return;
    shutdownFlag_ = false;
    workerThread_ = std::thread(&ParticleTextureManager::workerLoop, this);
    workerStarted_ = true;
    dbgPrint("[ptex] async worker thread started\n");
}

void ParticleTextureManager::workerLoop() {
    while (true) {
        int slot;
        {
            std::unique_lock<std::mutex> lk(asyncMutex_);
            asyncCV_.wait(lk, [this] { return shutdownFlag_ || !pendingSlots_.empty(); });
            if (shutdownFlag_ && pendingSlots_.empty()) return;
            if (pendingSlots_.empty()) continue;
            slot = pendingSlots_.front();
            pendingSlots_.pop();
        }
        // 后台线程执行CPU密集的纹理生成 (无GL调用, 线程安全)
        ptex::Texture tex;
        generateSlotPixels(slot, tex);
        {
            std::lock_guard<std::mutex> lk(asyncMutex_);
            completedTextures_.push_back({slot, std::move(tex)});
        }
    }
}

// ============================================================================
// ensureSlots — 异步: 将指定范围贴图加入后台生成队列, 不阻塞调用线程
// ============================================================================
void ParticleTextureManager::ensureSlots(int baseSlot, int count) {
    if (!layoutReady_) computeLayout();
    if (!workerStarted_) startWorker();
    int end = std::min(baseSlot + count, TEX_COUNT);
    int enqueued = 0;
    {
        std::lock_guard<std::mutex> lk(asyncMutex_);
        for (int slot = std::max(0, baseSlot); slot < end; slot++) {
            if (slotGenerated_[slot] || slotQueued_[slot]) continue;
            pendingSlots_.push(slot);
            slotQueued_[slot] = true;
            enqueued++;
        }
    }
    if (enqueued > 0) {
        asyncCV_.notify_one();
        dbgPrint("[ptex] ensureSlots(%d,%d): enqueued %d slots to async worker\n",
                 baseSlot, count, enqueued);
    }
}

// ============================================================================
// ensureSlotsSync — 同步生成(仅测试代码使用): 阻塞直到所有贴图生成+拷贝完成
// ============================================================================
void ParticleTextureManager::ensureSlotsSync(int baseSlot, int count) {
    if (!layoutReady_) computeLayout();
    int end = std::min(baseSlot + count, TEX_COUNT);
    for (int slot = std::max(0, baseSlot); slot < end; slot++) {
        if (!slotGenerated_[slot]) {
            ptex::Texture tex;
            generateSlotPixels(slot, tex);
            if (tex.valid() && slot < (int)atlas_.entries.size()) {
                const auto& e = atlas_.entries[slot];
                int copyW = std::min(tex.width, e.w);
                int copyH = std::min(tex.height, e.h);
                for (int y = 0; y < copyH; y++) {
                    memcpy(atlas_.texture.pixel(e.x, e.y + y), tex.pixel(0, y), copyW * 4);
                }
            }
            slotGenerated_[slot] = true;
        }
        slotUploaded_[slot] = false;
        pendingUploadStart_ = std::min(pendingUploadStart_, slot);
        pendingUploadEnd_ = std::max(pendingUploadEnd_, slot + 1);
    }
}

// ============================================================================
// flushPendingUploads — 拾取worker完成的纹理 + 批量上传GPU (必须在GL上下文中调用)
// ============================================================================
void ParticleTextureManager::flushPendingUploads() {
    // 1. 拾取worker线程完成的纹理, 拷贝到atlas CPU缓冲
    {
        std::vector<std::pair<int, ptex::Texture>> completed;
        {
            std::lock_guard<std::mutex> lk(asyncMutex_);
            if (!completedTextures_.empty())
                completed.swap(completedTextures_);
        }
        for (auto& [slot, tex] : completed) {
            if (tex.valid() && slot < (int)atlas_.entries.size()) {
                const auto& e = atlas_.entries[slot];
                for (int y = 0; y < tex.height; y++) {
                    memcpy(atlas_.texture.pixel(e.x, e.y + y), tex.pixel(0, y), tex.width * 4);
                }
            }
            slotGenerated_[slot] = true;
            slotQueued_[slot] = false;
            if (!slotUploaded_[slot]) {
                pendingUploadStart_ = std::min(pendingUploadStart_, slot);
                pendingUploadEnd_ = std::max(pendingUploadEnd_, slot + 1);
            }
        }
        if (!completed.empty())
            dbgPrint("[ptex] flushPendingUploads: picked up %d completed textures from worker\n",
                     (int)completed.size());
    }

    // 2. 上传待上传区域到GPU
    if (pendingUploadStart_ >= pendingUploadEnd_) return;
    if (!atlasTexture_) return;

    // 找出待上传区域的bounding box (atlas像素坐标)
    // 只上传已生成的槽位, 绝不把空白槽标成 uploaded (否则后续生成无法再上传)
    int minX = INT_MAX, minY = INT_MAX, maxX = 0, maxY = 0;
    for (int slot = pendingUploadStart_; slot < pendingUploadEnd_; slot++) {
        if (slotUploaded_[slot]) continue;
        if (!slotGenerated_[slot]) continue;
        const auto& e = atlas_.entries[slot];
        minX = std::min(minX, e.x);
        minY = std::min(minY, e.y);
        maxX = std::max(maxX, e.x + e.w);
        maxY = std::max(maxY, e.y + e.h);
        slotUploaded_[slot] = true;
    }
    if (minX >= maxX || minY >= maxY) {
        pendingUploadStart_ = TEX_COUNT;
        pendingUploadEnd_ = 0;
        return;
    }

    // 批量上传整个bounding box区域
    glBindTexture(GL_TEXTURE_2D, atlasTexture_);
    // 上传atlas中[minX,minY]-[maxX,maxY]的区域
    // 需要从atlas CPU缓冲中提取该区域的连续行
    int regionW = maxX - minX;
    int regionH = maxY - minY;
    std::vector<uint8_t> regionData(regionW * regionH * 4);
    for (int y = 0; y < regionH; y++) {
        memcpy(&regionData[y * regionW * 4],
               atlas_.texture.pixel(minX, minY + y),
               regionW * 4);
    }
    glTexSubImage2D(GL_TEXTURE_2D, 0, minX, minY, regionW, regionH,
                    GL_RGBA, GL_UNSIGNED_BYTE, regionData.data());
    if (pglGenerateMipmap) pglGenerateMipmap();
    glBindTexture(GL_TEXTURE_2D, 0);

    dbgPrint("[ptex] flushPendingUploads: slots %d-%d, region (%d,%d %dx%d)\n",
             pendingUploadStart_, pendingUploadEnd_ - 1, minX, minY, regionW, regionH);

    pendingUploadStart_ = TEX_COUNT;
    pendingUploadEnd_ = 0;
}

void ParticleTextureManager::generateAll() {
    // 生成所有148张贴图: 10叶+12瓣+10蒲公英+10纸+10火星+10萤火虫+10雪+10雨+10冰+10闪电+10火+10蒸+10烟+10烟花 + 6静态
    ptex::Texture textures[TEX_COUNT];
    uint32_t baseSeed = 12345;

    // === 10种树叶 (TEX_LEAF_BASE=0..9) — 经典默认色 ===
    { ptex::LeafParams lp; lp.width=512; lp.height=512;
      // 0: 柳叶 — 嫩绿
      lp.seed=1;lp.hue=98;lp.saturation=0.52f;lp.lightness=0.44f;lp.shape=ptex::LEAF_LANCEOLATE;lp.aspectRatio=0.35f;lp.serration=0.05f;lp.veins=5;textures[0]=ptex::generateLeaf(lp);
      // 1: 枫叶 — 枫叶红
      lp.seed=2;lp.hue=8;lp.saturation=0.90f;lp.lightness=0.42f;lp.shape=ptex::LEAF_PALMATE;lp.aspectRatio=1.08f;lp.serration=0.90f;lp.veins=5;textures[1]=ptex::generateLeaf(lp);
      // 2: 竹叶 — 翠绿
      lp.seed=3;lp.hue=128;lp.saturation=0.72f;lp.lightness=0.36f;lp.shape=ptex::LEAF_OBLANCEOLATE;lp.aspectRatio=0.40f;lp.serration=0.0f;lp.veins=9;textures[2]=ptex::generateLeaf(lp);
      // 3: 梧桐叶 — 黄绿
      lp.seed=4;lp.hue=75;lp.saturation=0.55f;lp.lightness=0.40f;lp.shape=ptex::LEAF_SYCAMORE;lp.aspectRatio=1.05f;lp.serration=0.90f;lp.veins=5;textures[3]=ptex::generateLeaf(lp);
      // 4: 常春藤 — 深绿
      lp.seed=5;lp.hue=115;lp.saturation=0.58f;lp.lightness=0.24f;lp.shape=ptex::LEAF_TRIFOILATE;lp.aspectRatio=1.28f;lp.serration=0.05f;lp.veins=5;textures[4]=ptex::generateLeaf(lp);
      // 5: 银杏叶 — 金黄
      lp.seed=6;lp.hue=48;lp.saturation=0.92f;lp.lightness=0.58f;lp.shape=ptex::LEAF_FAN;lp.aspectRatio=1.05f;lp.serration=0.08f;lp.veins=14;lp.veinContrast=0.04f;textures[5]=ptex::generateLeaf(lp);
      // 6: 桑叶 — 墨绿
      lp.seed=7;lp.hue=108;lp.saturation=0.62f;lp.lightness=0.32f;lp.shape=ptex::LEAF_CORDATE;lp.aspectRatio=1.14f;lp.serration=0.55f;lp.veins=7;lp.veinContrast=0.18f;textures[6]=ptex::generateLeaf(lp);
      // 7: 樱桃叶 — 鲜绿
      lp.seed=8;lp.hue=102;lp.saturation=0.60f;lp.lightness=0.38f;lp.shape=ptex::LEAF_OVATE;lp.aspectRatio=0.59f;lp.serration=0.40f;lp.veins=8;textures[7]=ptex::generateLeaf(lp);
      // 8: 橡树叶 — 橄榄绿
      lp.seed=9;lp.hue=78;lp.saturation=0.50f;lp.lightness=0.34f;lp.shape=ptex::LEAF_OAK;lp.aspectRatio=0.55f;lp.serration=0.20f;lp.veins=8;textures[8]=ptex::generateLeaf(lp);
      // 9: 桦树叶 — 黄绿
      lp.seed=10;lp.hue=68;lp.saturation=0.52f;lp.lightness=0.46f;lp.shape=ptex::LEAF_ELLIPTIC;lp.aspectRatio=0.65f;lp.serration=0.2f;lp.veins=6;textures[9]=ptex::generateLeaf(lp);
    }
    // === 12种花瓣 (TEX_PETAL_BASE=10..21) — 真实轮廓/比例 + 经典色 ===
    for (int i = 0; i < TEX_PETAL_COUNT; i++) {
        ptex::PetalParams pp;
        fillPetalParams(i, pp);
        textures[TEX_PETAL_BASE + i] = ptex::generatePetal(pp);
    }
    dbgPrint("[ptex] generateAll: leaves+petals done\n"); fflush(stderr);
    dbgPrint("[ptex] generateAll: leaves+petals done\n"); fflush(stderr);
    // === 10种蒲公英 (TEX_DAND_BASE=22..31) ===
    for(int i=0;i<10;i++) textures[TEX_DAND_BASE+i]=ptex::generateDandelionVariant(i,baseSeed);
    dbgPrint("[ptex] generateAll: dandelion done\n"); fflush(stderr);
    // === 10种纸片 (TEX_PAPER_BASE=32..41) ===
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
    // === 火星: 只用1个纹理 (风主指示) ===
    textures[TEX_SPARK_BASE]=ptex::generateSparkVariant(0,baseSeed);
    dbgPrint("[ptex] generateAll: spark done\n"); fflush(stderr);
    // === 萤火虫: 只用1个纹理 (风主指示) ===
    textures[TEX_FLY_BASE]=ptex::generateFireflyVariant(0,baseSeed);
    dbgPrint("[ptex] generateAll: firefly done\n"); fflush(stderr);
    // === 10种雪花 (TEX_SNOW_BASE) ===
    for(int i=0;i<10;i++) textures[TEX_SNOW_BASE+i]=ptex::generateSnowflakeVariant(i,baseSeed);
    dbgPrint("[ptex] generateAll: snow done\n"); fflush(stderr);
    // === 雨滴: 只用1个纹理 (风主指示) ===
    textures[TEX_RAIN_BASE]=ptex::generateRainVariant(0,baseSeed);
    dbgPrint("[ptex] generateAll: rain done\n"); fflush(stderr);
    // === 冰雹: 只用1个纹理 (风主指示) ===
    textures[TEX_HAIL_BASE]=ptex::generateHailVariant(0,baseSeed);
    dbgPrint("[ptex] generateAll: hail done\n"); fflush(stderr);
    // === 10种闪电 (TEX_LIGHT_BASE) ===
    for(int i=0;i<10;i++){ ptex::LightningParams lp; lp.width=256; lp.height=512; lp.seed=baseSeed+i*7; lp.jaggedness=0.4f+i*0.08f; lp.branches=2+i; lp.glowWidth=2.0f+i*0.3f; textures[TEX_LIGHT_BASE+i]=ptex::generateLightning(lp); }
    // === 10种火焰 (TEX_FIRE_BASE) ===
    for(int i=0;i<10;i++){ ptex::FireParams fp; fp.width=128; fp.height=128; fp.seed=baseSeed+i*11; fp.intensity=0.85f+i*0.03f; fp.turbulenceScale=3.0f+i*0.3f; textures[TEX_FIRE_BASE+i]=ptex::generateFire(fp); }
    // === 10种蒸汽/云雾模型 (TEX_STEAM_BASE) ===
    for(int i=0;i<10;i++) textures[TEX_STEAM_BASE+i]=ptex::generateSteamVariant(i, baseSeed);
    // === 10种烟雾 (TEX_SMOKE_BASE) ===
    for(int i=0;i<10;i++) textures[TEX_SMOKE_BASE+i]=ptex::generateSmokeVariant(i,baseSeed);
    // === 10种烟花 (TEX_FW_BASE) ===
    for(int i=0;i<10;i++) textures[TEX_FW_BASE+i]=ptex::generateFireworkVariant(i,baseSeed);
    // === 静态效果贴图 (142..147) — 128x128 (风主指示) ===
    { ptex::LaserParams lp; lp.width=128; lp.height=128; textures[TEX_LASER]=ptex::generateLaser(lp); }
    { ptex::InkParams ip; ip.width=128; ip.height=128; textures[TEX_INK]=ptex::generateInk(ip); }
    { ptex::WaterParams wp; wp.width=128; wp.height=128; textures[TEX_WATER]=ptex::generateWater(wp); }
    { ptex::FrostedGlassParams fp; fp.width=128; fp.height=128; textures[TEX_FROST]=ptex::generateFrostedGlass(fp); }
    { ptex::CrackParams cp; cp.width=128; cp.height=128; textures[TEX_CRACK]=ptex::generateCrack(cp); }
    textures[TEX_PERLIN]=ptex::generatePerlin(256,256,42,4.0f,5);
    // === 10种昆虫 (TEX_INSECT_BASE) ===
    for(int i=0;i<TEX_INSECT_COUNT;i++) textures[TEX_INSECT_BASE+i]=ptex::generateInsectVariant(i,baseSeed);
    // === Worley流光噪音纹理 ===
    textures[TEX_WORLEY_FLOW]=ptex::generateWorleyFlow(128,128);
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
    // 先停止worker线程
    if (workerStarted_) {
        shutdownFlag_ = true;
        asyncCV_.notify_all();
        if (workerThread_.joinable()) workerThread_.join();
        workerStarted_ = false;
    }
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
// stb_image声明 (用于cache加载)
#define STB_IMAGE_IMPLEMENTATION_ALREADY
#include "stb_image.h"

// ============================================================================
// Atlas纹理Cache — 预生成, 避免每次运行时逐slot生成
// 文件格式: [magic(4)] [version(4)] [atlasW(4)] [atlasH(4)] [entryCount(4)]
//           [entries: x,y,w,h per entry] [RGBA pixel data]
// ============================================================================

static const uint32_t CACHE_MAGIC = 0x46434154; // "FCAT"
static const uint32_t CACHE_VERSION = 1;

bool ParticleTextureManager::saveAtlasCache(const char* path) {
    if (!layoutReady_) computeLayout();
    // 确保所有slot已生成
    ensureSlotsSync(0, TEX_COUNT);
    if (!atlas_.texture.valid()) return false;

    FILE* fp = fopen(path, "wb");
    if (!fp) { dbgPrint("[ptex] saveAtlasCache: 无法创建 %s\n", path); return false; }

    fwrite(&CACHE_MAGIC, 4, 1, fp);
    fwrite(&CACHE_VERSION, 4, 1, fp);
    int w = atlas_.texture.width, h = atlas_.texture.height;
    fwrite(&w, 4, 1, fp);
    fwrite(&h, 4, 1, fp);
    int entryCount = (int)atlas_.entries.size();
    fwrite(&entryCount, 4, 1, fp);
    for (auto& e : atlas_.entries) {
        fwrite(&e.x, 4, 1, fp);
        fwrite(&e.y, 4, 1, fp);
        fwrite(&e.w, 4, 1, fp);
        fwrite(&e.h, 4, 1, fp);
    }
    // RGBA像素数据
    size_t dataSize = (size_t)w * h * 4;
    fwrite(atlas_.texture.data.data(), 1, dataSize, fp);
    fclose(fp);
    dbgPrint("[ptex] Atlas cache已保存: %s (%dx%d, %d entries, %.1fMB)\n",
             path, w, h, entryCount, dataSize / 1048576.0);
    return true;
}

bool ParticleTextureManager::loadAtlasCache(const char* path) {
    FILE* fp = fopen(path, "rb");
    if (!fp) return false;

    uint32_t magic = 0, version = 0;
    if (fread(&magic, 4, 1, fp) != 1 || magic != CACHE_MAGIC) { fclose(fp); return false; }
    if (fread(&version, 4, 1, fp) != 1 || version != CACHE_VERSION) { fclose(fp); return false; }

    int w = 0, h = 0, entryCount = 0;
    if (fread(&w, 4, 1, fp) != 1 || fread(&h, 4, 1, fp) != 1 ||
        fread(&entryCount, 4, 1, fp) != 1) { fclose(fp); return false; }

    // 确保layout已计算(用于校验cache匹配)
    if (!layoutReady_) computeLayout();
    if (w != atlas_.texture.width || h != atlas_.texture.height ||
        entryCount != (int)atlas_.entries.size()) {
        dbgPrint("[ptex] Atlas cache尺寸不匹配 (cache=%dx%d/%d, layout=%dx%d/%d), 跳过\n",
                 w, h, entryCount, atlas_.texture.width, atlas_.texture.height,
                 (int)atlas_.entries.size());
        fclose(fp);
        return false;
    }

    // 校验entry布局
    for (int i = 0; i < entryCount; i++) {
        int ex, ey, ew, eh;
        if (fread(&ex, 4, 1, fp) != 1 || fread(&ey, 4, 1, fp) != 1 ||
            fread(&ew, 4, 1, fp) != 1 || fread(&eh, 4, 1, fp) != 1) { fclose(fp); return false; }
        if (ex != atlas_.entries[i].x || ey != atlas_.entries[i].y ||
            ew != atlas_.entries[i].w || eh != atlas_.entries[i].h) {
            dbgPrint("[ptex] Atlas cache entry %d 布局不匹配, 跳过\n", i);
            fclose(fp);
            return false;
        }
    }

    // 读取像素数据
    size_t dataSize = (size_t)w * h * 4;
    if (atlas_.texture.data.size() < dataSize)
        atlas_.texture.data.resize(dataSize);
    if (fread(atlas_.texture.data.data(), 1, dataSize, fp) != dataSize) {
        fclose(fp);
        return false;
    }
    fclose(fp);

    // 所有slot标记为已生成+已上传(下次flushPendingUploads会上传到GPU)
    for (int i = 0; i < TEX_COUNT; i++) {
        slotGenerated_[i] = true;
        slotUploaded_[i] = false;
    }
    pendingUploadStart_ = 0;
    pendingUploadEnd_ = TEX_COUNT;

    dbgPrint("[ptex] Atlas cache已加载: %s (%dx%d, %.1fMB), 所有slot就绪\n",
             path, w, h, dataSize / 1048576.0);
    return true;
}

// v29g: 导出实际渲染采样的完整atlas贴图 (供验证)
void saveAtlasToPNG(const char* path) {
    if (!g_particleTextures) return;
    g_particleTextures->ensureSlotsSync(0, TEX_COUNT);
    g_particleTextures->saveAtlasPNG(path);
}

// 全局接口: 保存/加载atlas cache
bool saveAtlasCache(const char* path) {
    if (!g_particleTextures) return false;
    return g_particleTextures->saveAtlasCache(path);
}

// ============================================================================
// Worley循环纹理Cache — 256x32768 RGBA = 32MB, CPU生成耗秒级
// 文件格式: [magic(4)] [version(4)] [w(4)] [h(4)] [RGBA data]
// ============================================================================
static const uint32_t WORLEY_CACHE_MAGIC = 0x46435752; // "FCWR"
static const uint32_t WORLEY_CACHE_VERSION = 1;

bool ParticleTextureManager::saveWorleyCache(const char* path) {
    // 先确保worley数据已生成
    ensureWorleyCycleTex();
    // 从GPU回读不方便, 直接重新生成CPU数据用于cache
    ptex::Texture tex = ptex::generateWorleyCycle(256, 256*128, 42, 10.0f, 1.0f);
    FILE* fp = fopen(path, "wb");
    if (!fp) { dbgPrint("[ptex] saveWorleyCache: 无法创建 %s\n", path); return false; }
    uint32_t w = 256, h = 256*128;
    fwrite(&WORLEY_CACHE_MAGIC, 4, 1, fp);
    fwrite(&WORLEY_CACHE_VERSION, 4, 1, fp);
    fwrite(&w, 4, 1, fp);
    fwrite(&h, 4, 1, fp);
    size_t dataSize = (size_t)w * h * 4;
    fwrite(tex.data.data(), 1, dataSize, fp);
    fclose(fp);
    dbgPrint("[ptex] Worley cache已保存: %s (%dx%d, %.1fMB)\n", path, w, h, dataSize/1048576.0);
    return true;
}

bool ParticleTextureManager::loadWorleyCache(const char* path) {
    FILE* fp = fopen(path, "rb");
    if (!fp) return false;
    uint32_t magic=0, version=0, w=0, h=0;
    if (fread(&magic,4,1,fp)!=1 || magic != WORLEY_CACHE_MAGIC) { fclose(fp); return false; }
    if (fread(&version,4,1,fp)!=1 || version != WORLEY_CACHE_VERSION) { fclose(fp); return false; }
    if (fread(&w,4,1,fp)!=1 || fread(&h,4,1,fp)!=1) { fclose(fp); return false; }
    if (w != 256 || h != 256u*128) { fclose(fp); return false; }
    size_t dataSize = (size_t)w * h * 4;
    std::vector<uint8_t> data(dataSize);
    if (fread(data.data(), 1, dataSize, fp) != dataSize) { fclose(fp); return false; }
    fclose(fp);
    // 直接上传到GPU
    glGenTextures(1, &worleyCycleTex_);
    glBindTexture(GL_TEXTURE_2D, worleyCycleTex_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexImage2D(GL_TEXTURE_2D, 0, 0x8058, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    dbgPrint("[ptex] Worley cache已加载: %s (%dx%d, %.1fMB)\n", path, w, h, dataSize/1048576.0);
    return true;
}

// ============================================================================
// Perlin法线贴图Cache — 256x256 RGBA
// ============================================================================
static const uint32_t PERLIN_CACHE_MAGIC = 0x4643504C; // "FCPL"
static const uint32_t PERLIN_CACHE_VERSION = 1;

bool ParticleTextureManager::savePerlinCache(const char* path) {
    ensurePerlinNormalTex();
    // 重新生成CPU数据用于cache (与ensurePerlinNormalTex逻辑一致)
    const int W=256, H=256;
    ptex::Texture tex; tex.width=W; tex.height=H; tex.data.resize((size_t)W*H*4, 0);
    ptex::PerlinNoise2D perlin(42);
    std::vector<float> height(W*H);
    const float freq=8.0f;
    for(int y=0;y<H;y++) for(int x=0;x<W;x++)
        height[y*W+x] = ptex::fbm2D(perlin, (float)x/W*freq, (float)y/H*freq, 4);
    const float gradScale=(float)W/freq;
    for(int y=0;y<H;y++) for(int x=0;x<W;x++) {
        float h=height[y*W+x], hx=height[y*W+((x+1)%W)], hy=height[((y+1)%H)*W+x];
        float dhdx=(hx-h)*gradScale, dhdy=(hy-h)*gradScale;
        uint8_t* p=tex.pixel(x,y);
        p[0]=(uint8_t)(std::clamp(h*0.5f+0.5f,0.0f,1.0f)*255);
        p[1]=(uint8_t)(std::clamp(dhdx*0.25f+0.5f,0.0f,1.0f)*255);
        p[2]=(uint8_t)(std::clamp(dhdy*0.25f+0.5f,0.0f,1.0f)*255);
        p[3]=255;
    }
    FILE* fp=fopen(path,"wb");
    if(!fp){dbgPrint("[ptex] savePerlinCache: 无法创建 %s\n",path);return false;}
    fwrite(&PERLIN_CACHE_MAGIC,4,1,fp);
    fwrite(&PERLIN_CACHE_VERSION,4,1,fp);
    fwrite(&tex.width,4,1,fp);
    fwrite(&tex.height,4,1,fp);
    size_t dataSize=(size_t)W*H*4;
    fwrite(tex.data.data(),1,dataSize,fp);
    fclose(fp);
    dbgPrint("[ptex] Perlin cache已保存: %s (%dx%d)\n",path,W,H);
    return true;
}

bool ParticleTextureManager::loadPerlinCache(const char* path) {
    FILE* fp=fopen(path,"rb");
    if(!fp) return false;
    uint32_t magic=0,version=0,w=0,h=0;
    if(fread(&magic,4,1,fp)!=1||magic!=PERLIN_CACHE_MAGIC){fclose(fp);return false;}
    if(fread(&version,4,1,fp)!=1||version!=PERLIN_CACHE_VERSION){fclose(fp);return false;}
    if(fread(&w,4,1,fp)!=1||fread(&h,4,1,fp)!=1){fclose(fp);return false;}
    if(w!=256||h!=256){fclose(fp);return false;}
    size_t dataSize=(size_t)w*h*4;
    std::vector<uint8_t> data(dataSize);
    if(fread(data.data(),1,dataSize,fp)!=dataSize){fclose(fp);return false;}
    fclose(fp);
    glGenTextures(1,&perlinNormalTex_);
    glBindTexture(GL_TEXTURE_2D,perlinNormalTex_);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_REPEAT);
    glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,w,h,0,GL_RGBA,GL_UNSIGNED_BYTE,data.data());
    glBindTexture(GL_TEXTURE_2D,0);
    dbgPrint("[ptex] Perlin cache已加载: %s (%dx%d)\n",path,w,h);
    return true;
}

void ParticleTextureManager::generateAllTexCaches() {
    // 触发worley+perlin生成 (GPU纹理)
    ensureWorleyCycleTex();
    ensurePerlinNormalTex();
}

// 全局: 保存所有纹理cache到指定目录
bool saveAllTextureCaches(const char* dir) {
    if (!g_particleTextures) return false;
    bool ok = true;
    std::string atlasPath = std::string(dir) + "\\particle_atlas.cache";
    std::string worleyPath = std::string(dir) + "\\particle_worley.cache";
    std::string perlinPath = std::string(dir) + "\\particle_perlin.cache";
    ok &= g_particleTextures->saveAtlasCache(atlasPath.c_str());
    ok &= g_particleTextures->saveWorleyCache(worleyPath.c_str());
    ok &= g_particleTextures->savePerlinCache(perlinPath.c_str());
    return ok;
}

void ParticleTextureManager::saveAtlasPNG(const char* path) const {
    if (!atlas_.texture.valid()) return;
    // atlas数据bottom-to-top, 直接输出
    stbi_write_png(path, atlas_.texture.width, atlas_.texture.height, 4,
                   atlas_.texture.data.data(), atlas_.texture.width * 4);
    dbgPrint("[particle_tex] 导出实际atlas贴图: %s (%dx%d)\n",
             path, atlas_.texture.width, atlas_.texture.height);
}

void ParticleTextureManager::saveAtlasPNGs(const char* dir) const {
    if (!atlas_.texture.valid()) return;
    // 创建输出目录
    CreateDirectoryA(dir, nullptr);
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
            int vi = (int)i - TEX_STEAM_BASE;
            snprintf(name, sizeof(name), "Steam_%s", g_steamNames[vi].en);
        } else if (i < (size_t)TEX_SMOKE_BASE + 10) {
            int vi = (int)i - TEX_SMOKE_BASE;
            snprintf(name, sizeof(name), "Smoke_%s", g_smokeNames[vi].en);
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

void ParticleTextureManager::ensureWorleyCycleTex() {
    if (worleyCycleTex_) return;
    // 尝试从 exe\.cache 目录加载cache
    char exePath[MAX_PATH];
    if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
        char* slash = strrchr(exePath, '\\');
        if (slash) {
            *slash = '\0';
            std::string cacheDir = std::string(exePath) + "\\.cache";
            CreateDirectoryA(cacheDir.c_str(), nullptr);
            std::string cachePath = cacheDir + "\\particle_worley.cache";
            if (loadWorleyCache(cachePath.c_str())) return;
        }
    }
    // cache不存在, 实时生成
    ptex::Texture tex = ptex::generateWorleyCycle(256, 256*128, 42, 10.0f, 1.0f);
    glGenTextures(1, &worleyCycleTex_);
    glBindTexture(GL_TEXTURE_2D, worleyCycleTex_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexImage2D(GL_TEXTURE_2D, 0, 0x8058, 256, 256*128, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex.data.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    dbgPrint("[ptex] Worley循环纹理已生成: 256x%d (128帧), tex=%u\n", 256*128, worleyCycleTex_);
}

void ParticleTextureManager::ensurePerlinNormalTex() {
    if (perlinNormalTex_) return;
    // 尝试从 exe\.cache 目录加载cache
    char exePath[MAX_PATH];
    if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
        char* slash = strrchr(exePath, '\\');
        if (slash) {
            *slash = '\0';
            std::string cacheDir = std::string(exePath) + "\\.cache";
            CreateDirectoryA(cacheDir.c_str(), nullptr);
            std::string cachePath = cacheDir + "\\particle_perlin.cache";
            if (loadPerlinCache(cachePath.c_str())) return;
        }
    }
    // cache不存在, 实时生成
    // 预生成256x256 Perlin法线贴图: RGBA = (height, dhdx, dhdy, 1)
    // shader中一次texture()采样替代3次perlin3D调用
    // 纹理在UV空间以8个周期/轴tiling(GL_REPEAT), shader按 normalFreq/8 缩放
    const int W = 256, H = 256;
    ptex::Texture tex;
    tex.width = W; tex.height = H;
    tex.data.resize((size_t)W * H * 4, 0);
    ptex::PerlinNoise2D perlin(42);
    // 生成height field: 8个周期/轴, 使用fbm(4 octave)模拟perlin3D的细节
    std::vector<float> height(W * H);
    const float freq = 8.0f;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            float fx = (float)x / W * freq;
            float fy = (float)y / H * freq;
            height[y * W + x] = ptex::fbm2D(perlin, fx, fy, 4);
        }
    }
    // 计算梯度: 在noise-space中eps = 1/freq = 1/8个周期
    // dh = (h_neighbor - h) / eps_noise, 其中eps_noise = 1/8 (一个周期距离)
    // 相邻像素距离 = 1/W个UV, = 1/(W*freq)个noise unit
    // dh/dx_noise ≈ (h[x+1] - h[x]) * W * freq (差分→导数)
    const float gradScale = (float)W / freq;  // = 256/8 = 32
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            float h = height[y * W + x];
            float hx = height[y * W + ((x + 1) % W)];
            float hy = height[((y + 1) % H) * W + x];
            float dhdx = (hx - h) * gradScale;
            float dhdy = (hy - h) * gradScale;
            uint8_t* p = tex.pixel(x, y);
            p[0] = (uint8_t)(std::clamp(h * 0.5f + 0.5f, 0.0f, 1.0f) * 255);
            // 梯度范围约[-4,4], 用/4编码到[0,1]
            p[1] = (uint8_t)(std::clamp(dhdx * 0.25f + 0.5f, 0.0f, 1.0f) * 255);
            p[2] = (uint8_t)(std::clamp(dhdy * 0.25f + 0.5f, 0.0f, 1.0f) * 255);
            p[3] = 255;
        }
    }
    glGenTextures(1, &perlinNormalTex_);
    glBindTexture(GL_TEXTURE_2D, perlinNormalTex_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex.data.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    dbgPrint("[ptex] Perlin法线贴图已生成: %dx%d, tex=%u\n", W, H, perlinNormalTex_);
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
