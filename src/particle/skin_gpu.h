#pragma once
// GPU 骨骼动画资产 — 查看器与粒子 3D 模型共用。
// 运行期只在 GPU 上插值骨骼并蒙皮; 这里只保留加载期烘焙的关键帧。
#include <cstdint>
#include <vector>

namespace fbx {
struct FbxSceneData;
}

namespace particles {

constexpr int kSkinMaxNodes = 4096;
constexpr int kSkinMaxMatrices = 2048;

// 与 cs_skin_pose.hlsl SkinNode 逐字段同布局 (192B)
struct SkinNodeGpu {
    int32_t parent = -1;
    int32_t flags = 0; // bit0=bone bit1=meshNode
    float pad[2] = {};
    float bindT[4] = {};
    float bindR[4] = {0, 0, 0, 1};
    float bindS[4] = {1, 1, 1, 0};
    float g2b[4][4] = {};    // geometryToBone 列
    float invBind[4][4] = {}; // inv(bindNodeWorld) 列
};
static_assert(sizeof(SkinNodeGpu) == 192, "SkinNodeGpu hlsl");

// 与 cs_skin_pose.hlsl SkinMesh 同布局 (80B)
struct SkinMeshGpu {
    int32_t node = -1;
    int32_t weighted = 0;
    int32_t pad[2] = {};
    float g2w[4][4] = {}; // geometryToWorld 列
};
static_assert(sizeof(SkinMeshGpu) == 80, "SkinMeshGpu hlsl");

struct SkinClipGpu {
    int frame0 = 0;
    int frameCount = 0;
    float duration = 0;
    float fps = 30;
};

struct GpuSkinAsset {
    int nodeCount = 0;
    int meshCount = 0;
    int matrixCount = 0; // nodeCount + meshCount
    std::vector<SkinNodeGpu> nodes;
    std::vector<SkinMeshGpu> meshes;
    std::vector<SkinClipGpu> clips;
    std::vector<float> keys; // float4 流: 每节点每帧 3×float4 (T, Q, S)
    bool valid() const {
        return nodeCount > 0 && matrixCount > 0 &&
               (int)nodes.size() == nodeCount && !clips.empty();
    }
};

// buildFbxVariants(skeletal) 的共享根变换 + 资产
struct FbxSkinBuild {
    bool valid = false;
    GpuSkinAsset asset;
    float root[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
};

bool buildGpuSkinAsset(const fbx::FbxSceneData& scene, GpuSkinAsset& out);

// 列主序根矩阵: p' = R_yaw * S * (p - center), flipY 写入 Y 缩放符号
void skinRootFromBounds(float cx, float cy, float cz, float scale,
                        int yawQuarters, bool flipY, float out[16]);

// 主粒子系统与全屏系统同时装入 (asset=null 清除)
void publishGpuSkin(int type, const GpuSkinAsset* asset, const float root[16],
                    bool autoPlay);
void publishGpuSkinTime(int type, int clip, float timeSec, bool loop);

} // namespace particles
