#pragma once
// ============================================================================
// particle_mesh.h — 程序化粒子3D模型生成器
//
// 为每种粒子类型生成程序化3D网格模型:
//   - 树叶: 弯曲叶片网格 (非平面, 有弧度和厚度)
//   - 花瓣: 卷曲曲面网格
//   - 蒲公英: 球体+辐射线
//   - 纸片: 微弯四边形
//   - 雪花: 双面 billboard 贴图面片 (程序化雪晶贴图, 非 mesh)
//   - 火星/萤火虫: 小球+光晕
//   - 雨滴: 泪滴形
//   - 冰雹: 不规则球体
//
// 每个模型包含: 顶点数组 + UV + 法线 + 索引
// 模型数据上传到GPU SSBO, 渲染时用实例化绘制
// ============================================================================
#include <cmath>
#include <cstdint>
#include <vector>

namespace particles {

// ============================================================================
// 3D网格模型
// ============================================================================
struct MeshVertex {
    float x, y, z;    // 位置
    float u, v;       // UV
    float nx, ny, nz; // 法线
};

struct ParticleMesh {
    std::vector<MeshVertex> vertices;
    std::vector<uint16_t> indices;
    int textureIndex = 0;
    // R10f(风主#8292指示废除"10变体tri数一致"狗屁限制): 多变体合并mesh的
    // 每变体起始展开顶点偏移表(indices展开后顶点流中的绝对偏移, 共N+1项,
    // 末项=本type展开总数)。非空 → 上传端构建variantOffSSBO, VS按表寻址;
    // 空 → 兼容旧"均匀步长"模式(meshInfo.z=展开顶点数/变体数)。
    // 允许各变体顶点数/tri数完全不同 (鳐鞭尾2880 vs 鲨双叶2976 vs 鲸豚3000...)
    std::vector<int> variantOffsets;

    bool valid() const { return !vertices.empty() && !indices.empty(); }
};

// ============================================================================
// 程序化模型生成函数
// ============================================================================

// 树叶模型: 弯曲椭圆叶片
//   - 叶身弯曲(弧形z位移)
//   - 叶尖收窄
//   - 叶脉凹槽(法线变化)
//   subdivisions: 细分数 (横向×纵向)
ParticleMesh generateLeafMesh(int subdivX = 12, int subdivY = 8,
                              float curl = 0.3f, float aspectRatio = 0.5f,
                              int seed = 1);

// 花瓣模型: 卷曲水滴形曲面
ParticleMesh generatePetalMesh(int subdivX = 10, int subdivY = 8,
                               float curl = 0.4f, int seed = 1);

// 蒲公英种子: superset mesh (core+stem+seed+120 filaments)
// VS根据texIdx变体(0-9)选择性和变形渲染8+种形态
ParticleMesh generateDandelionMesh(int seed = 1);

// 纸片模型: 微弯四边形
ParticleMesh generatePaperMesh(float bend = 0.1f, int seed = 1);

// 雪花模型: 六臂分形结构 (3D)
ParticleMesh generateSnowflakeMesh(int branches = 6, int depth = 3,
                                    float radius = 0.5f, int seed = 1);

// 火星/光点模型: 小球
ParticleMesh generateSparkMesh(float radius = 0.3f, int subdiv = 8);

// 雨滴模型: 泪滴形
ParticleMesh generateRaindropMesh(int subdiv = 10);

// 冰雹模型: 不规则球体
ParticleMesh generateHailMesh(float radius = 0.4f, int subdiv = 8, int seed = 1);

// 通用四边形 (遗留, 天气/体积禁止使用)
ParticleMesh generateQuadMesh(float w = 1.0f, float h = 1.0f);

// === 真3D mesh (天气/体积 — 禁止 billboard / 2D贴图) ===
ParticleMesh generateCapsuleMesh(float radius = 0.12f, float halfLen = 0.55f,
                                 int sides = 10, int rings = 8);
ParticleMesh generateEllipsoidMesh(float rx = 0.5f, float ry = 0.55f, float rz = 0.5f,
                                   int subdiv = 10);
ParticleMesh generateBoltMesh(int segments = 12, float radius = 0.04f, int sides = 6);
ParticleMesh generateSplashCrownMesh(int spokes = 14, float radius = 0.55f);
ParticleMesh generateRippleRingMesh(int rings = 3, int segments = 40);
ParticleMesh generateVolumeBoxMesh(); // 体积 raymarch 包围盒代理
ParticleMesh generateVolumeBoxMeshSubdiv(int subdiv); // 高分辨率体积盒 (水波/水花)
// 体积步进包围盒 (非造型)
ParticleMesh generateUnitBoxMesh();

// 昆虫模型: 身体 + 4个翅膀(可程序化扇动)
// variant: 0-9 对应10种昆虫, 每种生成独立mesh(不同身体比例/翅膀大小)
// UV编码: u∈[0,1)=前翅, u∈[1,2)=后翅, u∈[2,3)=身体
ParticleMesh generateInsectMesh(int variant = 0);
// 每种昆虫variant的顶点数(统一), 用于VS偏移计算
int getInsectVertsPerVariant();

// #1679 飞鸟模型: 10种独立mesh (与昆虫同构, 合并到slot5, VS按texIdx偏移)
// UV编码: u∈[0,1)=翅内段, u∈[1,2)=翅外段, u∈[2,3)=尾羽, u∈[3,4)=头颈, u∈[4,5)=身体
// 翅膀贴图: TEX_FLY_BASE(52)+variant(0..9)
ParticleMesh generateBirdMesh(int variant);


// ============================================================================
// 模型库: 所有粒子类型的3D模型
// ============================================================================
class ParticleMeshLibrary {
public:
    bool init();
    void shutdown() { meshes.clear(); }

    const ParticleMesh& getMesh(int type) const { return meshes[type]; }
    int getMeshCount() const { return (int)meshes.size(); }
    const ParticleMesh* getAllMeshes() const { return meshes.data(); }
    // #1815: Lua set_mesh — 可变访问(整type重建后需重新setMeshData上传GPU)
    ParticleMesh* mutableMesh(int type) {
        return (type >= 0 && type < (int)meshes.size()) ? &meshes[type] : nullptr;
    }

    // === Mesh Cache (预生成, 避免每次运行时生成82728顶点) ===
    bool saveCache(const char* path);
    bool loadCache(const char* path);

private:
    std::vector<ParticleMesh> meshes;
    bool initFromScratch();
};

// 全局模型库
extern ParticleMeshLibrary* g_particleMeshes;

bool initParticleMeshes();
void shutdownParticleMeshes();
bool saveParticleMeshCache(const char* path);

} // namespace particles
