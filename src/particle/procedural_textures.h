#pragma once
// ============================================================================
// procedural_textures.h — 程序化贴图生成系统
//
// 提供14+种程序化贴图生成器，所有贴图通过CPU算法实时生成RGBA数据，
// 可直接上传到GPU纹理。支持参数化配置（颜色、尺寸、种子等）。
//
// 贴图类型:
//   1.  柏林噪音 (基础FBM纹理)
//   2.  各色树叶 (叶形+叶脉+渐变色)
//   3.  各色花瓣 (花形+渐变+纹理)
//   4.  纸张 (纤维纹理)
//   5.  火 (湍流火焰)
//   6.  雪花 (10种: 真实4/卡通3/玄幻3)
//   7.  闪电 (分支放电)
//   8.  水 (波纹叠加)
//   9.  冰 (晶体Voronoi)
//   10. 蒸汽 (柔化噪声)
//   11. 激光 (辉光束)
//   12. 各色墨渍 (流体扩散)
//   13. 毛玻璃 (模糊噪声)
//   14. 各种裂纹 (Voronoi边缘)
// ============================================================================
#include <cstdint>
#include <vector>
#include <string>

namespace ptex {

// ============================================================================
// 贴图数据结构
// ============================================================================
struct Texture {
    std::vector<uint8_t> data; // RGBA, row-major, bottom-to-top
    int width = 0;
    int height = 0;
    int channels = 4; // 固定RGBA

    bool valid() const { return !data.empty() && width > 0 && height > 0; }
    const uint8_t* pixel(int x, int y) const {
        return &data[(y * width + x) * 4];
    }
    uint8_t* pixel(int x, int y) {
        return &data[(y * width + x) * 4];
    }
};

// ============================================================================
// 通用参数
// ============================================================================
struct GenParams {
    int width = 256;
    int height = 256;
    uint32_t seed = 12345;
};

// ============================================================================
// 各贴图类型的专属参数
// ============================================================================
// 叶形枚举 — 每种对应真实植物
enum LeafShape {
    LEAF_OVATE,        // 1. 卵形 — 樱桃叶 Cherry (基部最宽, 先端尖)
    LEAF_CORDATE,      // 2. 心形 — 桑叶 (底双半圆相切, 弧边收尖)
    LEAF_PALMATE,      // 3. 掌状5裂 — 枫叶 Maple (裂深2/3, 边缘小锯齿)
    LEAF_LANCEOLATE,   // 4. 披针形 — 柳叶 Willow
    LEAF_FAN,          // 5. 扇形 — 银杏 Ginkgo (160°)
    LEAF_NEEDLE,       // 6. 针形 — 松针 Pine
    LEAF_OBLANCEOLATE, // 7. 倒披针形 — 竹叶 Bamboo
    LEAF_TRIFOILATE,   // 8. 三出复叶 — 三叶草/常春藤 Ivy
    LEAF_SAGITTATE,    // 9. 箭形 — 慈姑 Arrowhead
    LEAF_ELLIPTIC,     // 10. 椭圆形 — 桦树叶 Birch
    LEAF_SYCAMORE,     // 11. 梧桐叶 — 掌状5裂(4裂浅50%, 中央角+50%, 小锯齿)
    LEAF_OAK           // 12. 橡树叶 — 指头并拢圆凸裂片(不对称≤10%)
};

struct LeafParams {
    int width = 512, height = 512;
    uint32_t seed = 1;
    // 颜色 (HSL)
    float hue = 90.0f;       // 绿色默认, 秋叶调到30(橙)或0(红)
    float saturation = 0.7f;
    float lightness = 0.35f;
    int veins = 7;            // 侧脉数量
    float veinContrast = 0.4f;
    // 叶形
    LeafShape shape = LEAF_OVATE;
    float aspectRatio = 0.6f; // 宽/高
    float serration = 0.3f;   // 锯齿程度
};

// 花瓣形状枚举 — 每种对应真实植物花瓣轮廓
enum PetalShape {
    PETAL_ROUND,      // 圆形微尖 — 茉莉 Jasmine
    PETAL_POINTED,    // 宽圆浅凹 — 玫瑰 Rose (先端宽, 非菱形尖)
    PETAL_WAVY,       // 波浪缘匙形 — 风信子 Hyacinth
    PETAL_SPATULATE,  // 窄卵形 — 玉兰 Magnolia (长瓣, 非匙柄蝌蚪)
    PETAL_BUTTERFLY,  // 蝶形侧瓣 — 蝴蝶兰 Phalaenopsis
    PETAL_NOTCHED,    // 宽扁+深V缺 — 樱花 Cherry
    PETAL_FRILLED,    // 略瘦心形+浅V — 梅花 Plum (非康乃馨)
    PETAL_LANCEOLATE, // 窄长圆钝 — 彼岸花 SpiderLily / 菊花 Chrysanthemum
    PETAL_OBOVATE,    // 光滑圆卵 — 茶花 Camellia / 桃花 Peach / 腊梅 Wintersweet
    PETAL_TUBULAR     // 管状喇叭 — 牵牛 Morning Glory
};

struct PetalParams {
    int width = 512, height = 512;
    uint32_t seed = 1;
    PetalShape shape = PETAL_ROUND;
    float hue1 = 340.0f;      // 渐变色1 (基部)
    float hue2 = 300.0f;      // 渐变色2 (尖端)
    float saturation = 0.8f;
    float lightness = 0.6f;
    float curl = 0.15f;       // 卷曲程度
    float aspectRatio = 0.75f; // 宽/长, 写入贴图轮廓 (与叶子一致)
};

struct FireParams {
    int width = 256, height = 384;
    uint32_t seed = 1;
    float intensity = 1.0f;
    float turbulenceScale = 4.0f;
};

// 雪花风格 — 10种程序化贴图 (真实4 + 卡通3 + 玄幻3)
enum SnowStyle {
    SNOW_DENDRITE = 0,     // 1. 真实·枝状晶 — 六臂树状侧枝
    SNOW_SECTOR   = 1,     // 2. 真实·扇形板 — 六角板+径向棱脊
    SNOW_NEEDLE   = 2,     // 3. 真实·针柱晶 — 细长六棱柱
    SNOW_STELLAR  = 3,     // 4. 真实·星状板 — 宽臂星形薄板
    SNOW_CARTOON_STAR  = 4,// 5. 卡通·六角星 — 粗线条高对比
    SNOW_CARTOON_FLUFF = 5,// 6. 卡通·蓬松雪 — 圆润软边绒球
    SNOW_CARTOON_GEOM  = 6,// 7. 卡通·几何晶 — 描边六边形+辐条
    SNOW_FANTASY_RUNE  = 7,// 8. 玄幻·符文晶 — 辉光符环
    SNOW_FANTASY_SPIRAL= 8,// 9. 玄幻·螺旋冰 — 极光螺旋臂
    SNOW_FANTASY_PRISM = 9 // 10.玄幻·棱光莲 — 彩虹冰莲
};

struct SnowflakeParams {
    int width = 256, height = 256;
    uint32_t seed = 1;
    int branches = 6;
    int depth = 4;            // 分形迭代深度
    float thickness = 2.0f;
    SnowStyle style = SNOW_DENDRITE;
};

struct LightningParams {
    int width = 256, height = 512;
    uint32_t seed = 1;
    float jaggedness = 0.7f;  // 锯齿程度
    int branches = 4;         // 分支数量
    float glowWidth = 3.0f;
};

struct WaterParams {
    int width = 256, height = 256;
    uint32_t seed = 1;
    float wavelength = 16.0f;
    float amplitude = 0.3f;
    int waves = 5;
};

struct IceParams {
    int width = 256, height = 256;
    uint32_t seed = 1;
    float density = 4.0f;     // Voronoi密度
    float crystalSharpness = 0.8f;
};

struct SteamParams {
    int width = 256, height = 256;
    uint32_t seed = 1;
    float softness = 0.6f;
    float billowScale = 3.0f;
};

struct LaserParams {
    int width = 256, height = 512;
    float hue = 0.0f;         // 红色默认
    float coreWidth = 0.15f;
    float glowFalloff = 2.0f;
};

struct InkParams {
    int width = 256, height = 256;
    uint32_t seed = 1;
    float hue = 220.0f;       // 蓝色默认
    float saturation = 0.8f;
    float spread = 0.7f;      // 扩散范围
    int splatterCount = 5;
};

struct FrostedGlassParams {
    int width = 256, height = 256;
    uint32_t seed = 1;
    float noiseScale = 8.0f;
    float opacity = 0.5f;
};

struct CrackParams {
    int width = 256, height = 256;
    uint32_t seed = 1;
    float density = 3.0f;     // Voronoi密度
    float crackWidth = 1.5f;
    float roughness = 0.5f;
};

// ============================================================================
// 贴图生成函数 — 返回RGBA贴图
// ============================================================================
Texture generatePerlin(int w, int h, uint32_t seed = 1,
                       float scale = 4.0f, int octaves = 5);

Texture generateLeaf(const LeafParams& p);
Texture generatePetal(const PetalParams& p);
// 纸片10变体贴图 (#2549 原lua/particle-papers.lua生成器移植; 确定性LCG):
// 0报纸/1纸巾/2信纸/3揉皱/4撕裂/5碎屑/6彩红/7彩金/8彩蓝/9彩虹, 128×128不透明
Texture generatePaperVariant(int variant, uint32_t seed);
// 器物(#2605)10变体纹理 256×256: 0啤酒瓶/1易拉罐/2瓷花瓶/3瓦罐/4木箱/
// 5宝箱/6油桶/7橡木桶/8足球/9网球 (数据行y=0 ↔ mesh v=0物体底部)
Texture generateArtifactTexture(int kind, uint32_t seed);
// 器物(#2662)10变体专用结构化法线贴图 256×256 — 高度场与albedo同布局
// 同特征(板缝/箍/标签), 编码R=幅度amp G=dhdx/4+.5 B=dhdy/4+.5;
// seed须与albedo一致(2605+kind)保证特征逐像素对齐
Texture generateArtifactNormal(int kind, uint32_t seed);
Texture generateFire(const FireParams& p);
Texture generateSnowflake(const SnowflakeParams& p);
Texture generateLightning(const LightningParams& p);
Texture generateWater(const WaterParams& p);
Texture generateIce(const IceParams& p);
Texture generateSteam(const SteamParams& p);
Texture generateLaser(const LaserParams& p);
Texture generateInk(const InkParams& p);
Texture generateFrostedGlass(const FrostedGlassParams& p);
Texture generateCrack(const CrackParams& p);

// ============================================================================
// 参数化变体生成器 — 每种类型10种完全不同的形态
// ============================================================================
Texture generateSparkVariant(int variant, uint32_t seed);
Texture generateEmberTexture(uint32_t seed);   // 炽热余烬(陨石拖尾/溅射专用slot165)
Texture generateSnowflakeVariant(int variant, uint32_t seed);
Texture generateRainVariant(int variant, uint32_t seed);
Texture generateDandelionVariant(int variant, uint32_t seed);
// 泡泡薄膜基础纹理 (#2432 slot167): 近白基底+皂液浓度不均微扰+微瑕疵(虹彩FS程序化,
// 纹理做alpha/厚度调制; RGB供薄膜基色, A=厚度扰动0.5±0.5)
Texture generateBubbleTexture(uint32_t seed);
// 烟雾为纯体积升腾渲染, 无2D贴图(无generateSmokeVariant)
// 萤火虫并入流光发光模型(无generateFireflyVariant)
Texture generateBirdWingVariant(int variant, uint32_t seed); // 飞鸟翅膀×10种
Texture generateFireworkVariant(int variant, uint32_t seed);
Texture generateHailVariant(int variant, uint32_t seed);
// 雪雹 — 冰雹槽位10变体贴图 (雪flake×4/冰雹×2/陨石×4, 全覆盖不透明)
Texture generateSnowBoltVariant(int variant, uint32_t seed);
// 鱼群 — 鱼皮肤贴图 (体色渐变+鳞片+条纹/斑块)
Texture generateFishSkinVariant(int variant, uint32_t seed);
// 鱼眼贴图 (琥珀虹膜+黑瞳+高光, 外圈alpha=0配alpha-test面片)
Texture generateFishEye(uint32_t seed);
Texture generateInsectVariant(int variant, uint32_t seed);

// 内嵌蝴蝶翅膀PNG: 进atlas前单边≤128 (超限按比例缩小), 不预拼mega-texture
// wingId: 0 swallow_hind 1 swallow_fore 2 pierid_hind 3 pierid_fore 4 monarch_hind 5 monarch_fore
bool getEmbeddedInsectWingSize(int wingId, int* w, int* h);
Texture loadEmbeddedInsectWing(int wingId);

// Worley流光噪音纹理 (128x128, RGBA, R=F1 G=F2 B=edge A=1)
// 用于炫彩蝶流光UV动画, 打包进atlas
Texture generateWorleyFlow(int width, int height);

// Perlin法线贴图CPU生成 (256x256, RGBA = height/dhdx/dhdy/1, 8周期tiling)
// 与 savePerlinCache/ensurePerlinNormalTex 数据完全一致 (异步路径共用)
Texture generatePerlinNormalCPU();

// ============================================================================
// 纹理图集 (Atlas) — 将多个贴图打包到一个大贴图中
// ============================================================================
struct AtlasEntry {
    int x, y, w, h;           // 在图集页中的位置
    float u0, v0, u1, v1;     // UV坐标(按所在页尺寸归一化)
    int page = 0;             // 所在图集页(硬件受限分片)
};

struct TextureAtlas {
    // 分页图集(atlas尺寸只受硬件限制, 满则多张)。
    // 页统一尺寸(pages[i].width/height 相同 — GL_TEXTURE_2D_ARRAY 要求)。
    std::vector<Texture> pages;       // 每页CPU像素镜像(空pages=空atlas)
    std::vector<AtlasEntry> entries;
    // 从若干贴图构建图集(shelf行排; 页高/宽超maxDim溢出到新页)。
    // maxDim<=0 时兜底8192(无GL上下文场景); 正常路径调用方传硬件限制。
    static TextureAtlas build(const Texture* textures, int count,
                              int padding = 2, int maxDim = 0);
    int pageCount() const { return (int)pages.size(); }
};

} // namespace ptex
