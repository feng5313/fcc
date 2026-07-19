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
enum TexSlot : int {
    TEX_LEAF = 0,       // 树叶
    TEX_PETAL,          // 花瓣
    TEX_PAPER,          // 纸张
    TEX_FIRE,           // 火焰
    TEX_SNOWFLAKE,      // 雪花
    TEX_DANDELION,      // 蒲公英 (用花瓣形状)
    TEX_RAIN,           // 雨滴
    TEX_LIGHTNING,      // 闪电
    TEX_ICE,            // 冰
    TEX_STEAM,          // 蒸汽
    TEX_SPARK,          // 火星 (小亮点)
    TEX_SMOKE,          // 烟雾
    TEX_LASER,          // 激光
    TEX_INK,            // 墨渍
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
