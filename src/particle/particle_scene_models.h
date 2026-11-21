#pragma once
// ============================================================================
// particle_scene_models.h — #2772 导入3D模型统一管线资产存储
//
// 粒子系统导入模型(m2p)完全脱离mesh变体/图集粒子渲染管线 — 每类型持有
// 一个 gpu_scene::SceneGpu(主设备实例, 即3D模型查看器的渲染管线资源:
// 原生顶点流+材质表+贴图mip链), 由 particle_system_dx11_render 的场景
// 实例pass(vs/fs_scene_mesh粒子实例模式)绘入粒子RT。
//
// 数据流: m2p RPC线程 → sceneModelBuildData(纯CPU: 变体分组提取+静态
// geometryToWorld烘焙+fitLength归一化参数) → owner线程 sceneModelCommit
// (SceneGpu::build + 登记) → 渲染pass sceneModelOf(type) 消费。
// ============================================================================
#include <memory>
#include <vector>

#include "../gpu_scene/gpu_scene.h"

namespace fbx {
struct FbxSceneData;
}

namespace particles {

// CPU侧构建产物(跨线程移交; build时指针有效, shared_ptr保活)
struct SceneModelData {
    std::vector<float> verts8;   // 8N: x,y,z,u,v,nx,ny,nz(静态=世界域烘焙;
                                 //        蒙皮=bind pose局部)
    std::vector<float> skin8;    // 8N: bidx0..3, w0..3(蒙皮; 静态=slot0 w=1)
    gpuscene::BuildDesc desc;    // verts8/skin8指针 + 材质/子网格/贴图mip链
    // (#2808) 内容指纹(buildData算一次; commit幂等短路用 — 上游重试环
    // 每0.5s重放m2p时同内容跳过SceneGpu全量重建, 消除tex2d/srv churn)
    uint64_t contentHash = 0;
    // 每变体: 子网格索引表(desc.submeshes序=drawOrder序: 不透明在前,
    // 透明在后按z远→近) + 静态归一化参数(蒙皮变体=1/0, 骨根已含归一化)
    struct Variant {
        std::vector<int> subs;
        float scale = 1.0f;
        float center[3] = {0.0f, 0.0f, 0.0f};
    };
    std::vector<Variant> variants;
    bool skeletal = false;
};

// GPU资产(渲染pass消费; 全部访问仅主/owner线程)
struct SceneModelAsset {
    std::unique_ptr<gpuscene::SceneGpu> gpu;   // 主设备实例
    std::vector<SceneModelData::Variant> variants;
    bool skeletal = false;
    uint64_t contentHash = 0;   // (#2808) 建资产时的内容指纹(重复提交比对)
};

// CPU构建(RPC线程安全): variantMeshes[i]=变体i的mesh索引清单(可为空组);
// fitLength=全长归一化(与旧buildFbxVariants同语义: 旋转前世界X跨度=全长);
// skeletal=蒙皮类型(顶点留bind pose, 归一化由骨调色板根承担);
// yawQuarters=绕Y轴90°×k朝向(静态顶点旋转, 旋转后仍以旋转前X跨度归一);
// globalNorm=全部变体共用合并AABB归一化域(fbx_player取景语义 — 材质组
// 部件须同尺度拼装; false=per变体独立归一化, m2p多物种语义)。
// 返回null=无有效几何。
std::shared_ptr<SceneModelData> sceneModelBuildData(
    const fbx::FbxSceneData& scene,
    const std::vector<std::vector<int>>& variantMeshes,
    float fitLength, bool skeletal, int yawQuarters = 0,
    bool globalNorm = false);

// 注册(owner/主线程): SceneGpu::build+登记; 同类型重复注册=替换。
// 返回false=GPU build失败(资产不登记, 旧资产保留)。
bool sceneModelCommit(int type, std::shared_ptr<SceneModelData> data);

// 注销(类型卸载/重注册) — GPU资源释放, 须owner/主线程。
void sceneModelClear(int type);

// 查询(渲染pass; null=非场景模型类型/未就绪)
SceneModelAsset* sceneModelOf(int type);

}  // namespace particles
