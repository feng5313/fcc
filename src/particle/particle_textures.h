#pragma once
// ============================================================================
// particle_textures.h — 粒子系统纹理管理器
//
// 在初始化时生成所有程序化贴图, 打包到图集, 上传到GPU纹理
// 支持运行时重新生成 (颜色变化等)
// ============================================================================
#include "procedural_textures.h"
#include "particle_system.h"
#include <cstdint>
#include <vector>

namespace particles {

// 纹理槽位索引 (与粒子类型默认textureIndex对应)
// 叶10种 + 花瓣10种 + 纸6种变体 (不同颜色+形状)
enum TexSlot : int {
    // 树叶变体 (10种真实植物)
    TEX_LEAF1 = 0,      // 橡树 Oak — 卵形绿
    TEX_LEAF2,          // 银杏 Ginkgo — 扇形金黄
    TEX_LEAF3,          // 枫叶 Maple — 掌状橙
    TEX_LEAF4,          // 红枫 Red Maple — 掌状深红
    TEX_LEAF5,          // 柳叶 Willow — 披针形
    TEX_LEAF6,          // 紫叶李 Plum — 心形紫
    TEX_LEAF7,          // 竹叶 Bamboo — 倒披针
    TEX_LEAF8,          // 三叶草 Clover — 三出复叶
    TEX_LEAF9,          // 慈姑 Arrowhead — 箭形
    TEX_LEAF10,         // 桂花 Osmanthus — 椭圆形
    // 花瓣变体 (10种真实植物)
    TEX_PETAL1,         // 樱花 Cherry Blossom — 圆瓣粉
    TEX_PETAL2,         // 玫瑰 Rose — 尖瓣红
    TEX_PETAL3,         // 茉莉 Jasmine — 波浪白
    TEX_PETAL4,         // 向日葵 Sunflower — 匙瓣黄
    TEX_PETAL5,         // 蝴蝶兰 Phalaenopsis — 蝶瓣紫
    TEX_PETAL6,         // 勿忘我 Forget-me-not — 凹瓣蓝
    TEX_PETAL7,         // 康乃馨 Carnation — 皱边粉红
    TEX_PETAL8,         // 剑兰 Gladiolus — 披针瓣橙红
    TEX_PETAL9,         // 茶花 Camellia — 倒卵瓣白
    TEX_PETAL10,        // 牵牛花 Morning Glory — 喇叭紫
    // 纸张变体 (6种)
    TEX_PAPER1,         // 白色光滑纸
    TEX_PAPER2,         // 米黄粗糙纸
    TEX_PAPER3,         // 灰色纤维纸
    TEX_PAPER4,         // 棕色牛皮纸
    TEX_PAPER5,         // 蓝色网格纸
    TEX_PAPER6,         // 粉色旧纸
    // 其他粒子类型贴图
    TEX_FIRE,
    TEX_SNOWFLAKE,
    TEX_DANDELION,
    TEX_RAIN,
    TEX_LIGHTNING,
    TEX_ICE,
    TEX_STEAM,
    TEX_SPARK,
    TEX_SMOKE,
    TEX_LASER,
    TEX_INK,
    // 静态效果贴图 (需求要求生成, 供UI/特殊效果使用)
    TEX_WATER,
    TEX_FROSTED_GLASS,
    TEX_CRACK,
    TEX_PERLIN,
    TEX_COUNT
};

class ParticleTextureManager {
public:
    // 初始化: 生成所有贴图, 构建图集, 创建GPU纹理
    bool init();
    void shutdown();

    // 重新生成指定槽位的贴图 (例如换颜色)
    void regenerateSlot(TexSlot slot);
    void regenerateLeaf(float hue);
    void regeneratePetal(float hue1, float hue2);

    // 获取GPU纹理句柄
    uint32_t getTextureHandle() const { return atlasTexture_; }

    // 获取图集UV (用于渲染时设置uniform)
    const ptex::AtlasEntry& getAtlasEntry(int slot) const {
        return atlas_.entries[slot];
    }
    // 返回紧凑的float数组: 每个entry 4个float [u0,v0,u1,v1]
    const float* getAtlasUVs() const { return atlasUVData_.data(); }
    int getAtlasCount() const { return (int)atlas_.entries.size(); }

    // 保存atlas和各贴图槽位为PNG (用于视觉验证)
    void saveAtlasPNGs(const char* dir) const;

private:
    ptex::TextureAtlas atlas_;
    std::vector<float> atlasUVData_; // 紧凑UV数组: [u0,v0,u1,v1] × count
    uint32_t atlasTexture_ = 0; // GL纹理句柄
    bool initialized_ = false;

    // 生成所有贴图并上传到GPU
    void generateAll();
    void uploadToGPU();
};

// 全局纹理管理器
extern ParticleTextureManager* g_particleTextures;

bool initParticleTextures();
void shutdownParticleTextures();

} // namespace particles
