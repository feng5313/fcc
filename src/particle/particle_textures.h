#pragma once
// ============================================================================
// particle_textures.h — 粒子系统纹理管理器
//
// 14种粒子类型 × 10变体 = 140种程序化贴图
// 每种变体具有完全不同的形态、颜色、大小
// ============================================================================
#include "procedural_textures.h"
#include "particle_system.h"
#include <cstdint>
#include <vector>

namespace particles {

// === 纹理槽位布局 ===
// 树叶: 11种真实植物
// 花瓣: 12种真实花卉
// 其余类型: 各10种变体
// 静态效果: 6种

// 树叶变体 (0-10): 11种
static constexpr int TEX_LEAF_BASE   = 0;
static constexpr int TEX_LEAF_COUNT  = 11;
// 花瓣变体 (11-22): 12种
static constexpr int TEX_PETAL_BASE  = 11;
static constexpr int TEX_PETAL_COUNT = 12;
// 蒲公英变体 (23-32): 10种
static constexpr int TEX_DAND_BASE   = 23;
// 纸片变体 (33-42): 10种
static constexpr int TEX_PAPER_BASE  = 33;
// 火星变体 (43-52): 10种
static constexpr int TEX_SPARK_BASE  = 43;
// 萤火虫变体 (53-62): 10种
static constexpr int TEX_FLY_BASE    = 53;
// 雪花变体 (63-72): 10种
static constexpr int TEX_SNOW_BASE   = 63;
// 雨滴变体 (73-82): 10种
static constexpr int TEX_RAIN_BASE   = 73;
// 冰雹变体 (83-92): 10种
static constexpr int TEX_HAIL_BASE   = 83;
// 闪电变体 (93-102): 10种
static constexpr int TEX_LIGHT_BASE  = 93;
// 火焰变体 (103-112): 10种
static constexpr int TEX_FIRE_BASE   = 103;
// 蒸汽变体 (113-122): 10种
static constexpr int TEX_STEAM_BASE  = 113;
// 烟雾变体 (123-132): 10种
static constexpr int TEX_SMOKE_BASE  = 123;
// 烟花变体 (133-142): 10种
static constexpr int TEX_FW_BASE     = 133;

// 静态效果贴图 (143+)
static constexpr int TEX_LASER   = 143;
static constexpr int TEX_INK     = 144;
static constexpr int TEX_WATER   = 145;
static constexpr int TEX_FROST   = 146;
static constexpr int TEX_CRACK   = 147;
static constexpr int TEX_PERLIN  = 148;

static constexpr int TEX_COUNT   = 149;

// 真实植物名称表 (用于UI显示和测试)
struct VariantName { const char* cn; const char* en; };
extern const VariantName g_leafNames[11];
extern const VariantName g_petalNames[12];

class ParticleTextureManager {
public:
    bool init();
    void shutdown();

    void regenerateSlot(int slot);
    void regenerateLeaf(float hue);
    void regeneratePetal(float hue1, float hue2);

    // 按需生成: 确保指定范围的贴图已生成并上传GPU
    void ensureSlots(int baseSlot, int count);
    // 处理待上传的贴图 (必须在GL上下文中调用)
    void flushPendingUploads();

    uint32_t getTextureHandle() const { return atlasTexture_; }
    const ptex::AtlasEntry& getAtlasEntry(int slot) const {
        return atlas_.entries[slot];
    }
    const float* getAtlasUVs() const { return atlasUVData_.data(); }
    int getAtlasCount() const { return (int)atlas_.entries.size(); }

    void saveAtlasPNGs(const char* dir) const;

    // 测试接口: 读取atlas中指定slot的像素数据(RGBA)
    // w/h=slot尺寸, stride=atlas行宽(用于像素寻址: px[(y*stride+x)*4])
    // 返回null表示slot无效
    const uint8_t* getSlotPixels(int slot, int& w, int& h, int& stride) const;

private:
    ptex::TextureAtlas atlas_;
    std::vector<float> atlasUVData_;
    uint32_t atlasTexture_ = 0;
    bool initialized_ = false;
    bool layoutReady_ = false;       // atlas布局是否已计算
    bool slotGenerated_[TEX_COUNT] = {}; // 每个slot是否已生成像素
    bool slotUploaded_[TEX_COUNT] = {};  // 每个slot是否已上传GPU
    int pendingUploadStart_ = TEX_COUNT; // 待上传范围起始
    int pendingUploadEnd_ = 0;           // 待上传范围结束

    void computeLayout();            // 只计算atlas布局(UV坐标), 不生成像素
    void generateSlotPixels(int slot, ptex::Texture& out); // 生成单个slot的像素
    void uploadSlotToGPU(int slot, const ptex::Texture& tex); // 上传单个slot到GPU atlas
    void generateAll();              // 生成全部(仅测试用)
    void uploadToGPU();              // 上传全部
};

extern ParticleTextureManager* g_particleTextures;
bool initParticleTextures();
void shutdownParticleTextures();

} // namespace particles