// ============================================================================
// particle_scene_models.cpp — #2772 导入3D模型统一管线资产存储实现
//
// 构建逻辑与查看器fbx_player.cpp buildGpuDesc同构(单一管线数据语义):
// 每mesh一个子网格(材质参数/双面/alphaMode直传), 不透明在前透明在后;
// 差异=静态类型顶点烘焙geometryToWorld世界位+per变体fitLength归一化参数
// (与旧buildFbxVariants归一化语义逐位一致: 世界X跨度=全长, 中心=变体
// 世界AABB中心), 蒙皮类型顶点留bind pose(归一化由骨调色板根承担,
// publishGpuSkin/buildGpuSkinAsset同源)。
// ============================================================================
#include "particle_scene_models.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>

#include "../fbx_math.h"
#include "../fbx_model.h"
#include "../log.h"
#include "particle_mesh.h"   // g_particleMeshes/requestMeshLibraryUpload(清库残留)

namespace particles {
namespace {

// type → GPU资产(仅主/owner线程访问 — m2p的owner回调写, 渲染pass读)
std::map<int, std::unique_ptr<SceneModelAsset>>& store() {
    static std::map<int, std::unique_ptr<SceneModelAsset>> s;
    return s;
}

}  // namespace

std::shared_ptr<SceneModelData> sceneModelBuildData(
    const fbx::FbxSceneData& scene,
    const std::vector<std::vector<int>>& variantMeshes,
    float fitLength, bool skeletal, int yawQuarters, bool globalNorm) {
    // mesh → 变体归属(一个mesh只属一个变体; 组提取由调用方完成)
    std::map<int, int> meshToVar;
    for (size_t vi = 0; vi < variantMeshes.size(); ++vi)
        for (int mi : variantMeshes[vi])
            if (mi >= 0 && mi < (int)scene.meshes.size())
                meshToVar[mi] = (int)vi;
    if (meshToVar.empty()) return nullptr;

    const int N = (int)scene.nodes.size();
    auto out = std::make_shared<SceneModelData>();
    out->skeletal = skeletal;
    out->variants.assign(variantMeshes.size(), {});

    // ---- 静态归一化参数(旋转前世界AABB — 与旧buildFbxVariants同语义:
    //      X跨度=全长, 中心=全件bounds中心; globalNorm=合并AABB共用域)。
    //      顶点流烘焙 rotY(yawQ·90°)·((P-center)·scale); 蒙皮变体=1/0
    //      (归一化由骨调色板根skinRoot承担)。 ----
    auto varAabb = [&](const std::vector<int>& meshes,
                       float* mn, float* mx) {
        mn[0] = mn[1] = mn[2] = 1e30f;
        mx[0] = mx[1] = mx[2] = -1e30f;
        for (int mi : meshes) {
            if (mi < 0 || mi >= (int)scene.meshes.size()) continue;
            const fbx::FbxMesh& m = scene.meshes[mi];
            for (size_t v = 0; v < m.vertexCount; ++v) {
                fbxm::Vec3 p = fbxm::mat4TransformPoint(
                    m.geometryToWorld, {m.px[v], m.py[v], m.pz[v]});
                float arr[3] = {p.x, p.y, p.z};
                for (int c = 0; c < 3; ++c) {
                    mn[c] = std::min(mn[c], arr[c]);
                    mx[c] = std::max(mx[c], arr[c]);
                }
            }
        }
        return mx[0] > mn[0] + 1e-5f || mx[1] > mn[1] + 1e-5f ||
               mx[2] > mn[2] + 1e-5f;
    };
    if (!skeletal) {
        float gmn[3] = {0, 0, 0}, gmx[3] = {0, 0, 0};
        bool gOk = false;
        if (globalNorm) {   // fbx_player取景域: 全变体合并AABB
            std::vector<int> all;
            for (const auto& vm : variantMeshes)
                all.insert(all.end(), vm.begin(), vm.end());
            gOk = varAabb(all, gmn, gmx);
        }
        for (size_t vi = 0; vi < out->variants.size(); ++vi) {
            const float* mn = gmn;
            const float* mx = gmx;
            float lmn[3], lmx[3];
            if (!globalNorm) {
                if (!varAabb(variantMeshes[vi], lmn, lmx)) continue;
                mn = lmn;
                mx = lmx;
            }
            if (globalNorm && !gOk) continue;
            // globalNorm=各向同性(取景域[-fit/2,+fit/2], fbx_player语义);
            // 否则=fitLength全长归一化(X跨度, m2p多物种语义)
            const float span =
                globalNorm
                    ? std::max({mx[0] - mn[0], mx[1] - mn[1],
                                mx[2] - mn[2], 1e-6f})
                    : std::max(mx[0] - mn[0], 1e-6f);
            out->variants[vi].scale =
                fitLength > 0 ? fitLength / span : 1.0f;
            out->variants[vi].center[0] = (mn[0] + mx[0]) * 0.5f;
            out->variants[vi].center[1] = (mn[1] + mx[1]) * 0.5f;
            out->variants[vi].center[2] = (mn[2] + mx[2]) * 0.5f;
        }
    }

    struct SubRec {
        int off, cnt, mat, var;
        float centroid[3];
        bool trans;
    };
    std::vector<SubRec> opaque, transparent;

    // ---- 顶点流 + 子网格记录(世界中心=透明排序近似用) ----
    int off = 0;
    for (int mi = 0; mi < (int)scene.meshes.size(); ++mi) {
        auto itV = meshToVar.find(mi);
        if (itV == meshToVar.end()) continue;
        const fbx::FbxMesh& m = scene.meshes[mi];
        const int nVar = itV->second;
        const size_t n = m.vertexCount;
        if (n < 3) continue;
        const bool weighted = skeletal && m.skinned && !m.boneIdx.empty() &&
                              m.boneIdx.size() >= n * 4 &&
                              m.boneW.size() >= n * 4;
        // 静态烘焙系数(本变体): rotY(yawQ·90°)·((P-center)·scale)
        const float vsc = skeletal ? 1.0f : out->variants[nVar].scale;
        const float vcx = skeletal ? 0.0f : out->variants[nVar].center[0];
        const float vcy = skeletal ? 0.0f : out->variants[nVar].center[1];
        const float vcz = skeletal ? 0.0f : out->variants[nVar].center[2];
        const int q = ((yawQuarters % 4) + 4) % 4;
        const float ca = (q & 1) ? 0.0f : 1.0f;
        const float sa = (q == 1) ? 1.0f : (q == 3) ? -1.0f : 0.0f;
        double cx = 0, cy = 0, cz = 0;
        for (size_t v = 0; v < n; ++v) {
            float px = m.px[v], py = m.py[v], pz = m.pz[v];
            float uu = m.u.empty() ? 0.f : m.u[v];
            float vv = m.v.empty() ? 0.f : m.v[v];
            float nx = m.nx.empty() ? 0.f : m.nx[v];
            float ny = m.ny.empty() ? 0.f : m.ny[v];
            float nz = m.nz.empty() ? 1.f : m.nz[v];
            if (!skeletal) {
                // 静态: 烘焙geometryToWorld世界位 → 中心化+fitLength归一化
                // → 绕Y朝向旋转(与旧buildFbxVariants变体流逐位同构;
                // 蒙皮矩阵链不经过本流 — 归一化/朝向由骨调色板根承担)
                fbxm::Vec3 p = fbxm::mat4TransformPoint(
                    m.geometryToWorld, {px, py, pz});
                float gx = (p.x - vcx) * vsc;
                float gy = (p.y - vcy) * vsc;
                float gz = (p.z - vcz) * vsc;
                px = ca * gx + sa * gz;
                py = gy;
                pz = -sa * gx + ca * gz;
                fbxm::Vec3 nn = fbxm::mat4TransformDir(
                    m.geometryToWorld, {nx, ny, nz});
                float tnx = ca * nn.x + sa * nn.z;
                nz = -sa * nn.x + ca * nn.z;
                nx = tnx;
                ny = nn.y;
            }
            float rec[8] = {px, py, pz, uu, vv, nx, ny, nz};
            out->verts8.insert(out->verts8.end(), rec, rec + 8);
            if (weighted) {
                for (int k = 0; k < 4; ++k)
                    out->skin8.push_back((float)m.boneIdx[v * 4 + k]);
                for (int k = 0; k < 4; ++k)
                    out->skin8.push_back(m.boneW[v * 4 + k]);
            } else if (skeletal) {
                // 蒙皮场景的刚性mesh: 槽矩阵N+mi权重1(与查看器buildGpuDesc
                // buildSkinTable槽语义一致 — 骨调色板CS填充该槽)
                float sk[8] = {(float)(N + mi), 0, 0, 0, 1, 0, 0, 0};
                out->skin8.insert(out->skin8.end(), sk, sk + 8);
            } else {
                float sk[8] = {0, 0, 0, 0, 1, 0, 0, 0};
                out->skin8.insert(out->skin8.end(), sk, sk + 8);
            }
            cx += px; cy += py; cz += pz;
        }
        const fbx::FbxMaterial* mat =
            m.material >= 0 && m.material < (int)scene.materials.size()
                ? &scene.materials[m.material] : nullptr;
        const fbx::FbxTexture* tex =
            mat && mat->texture >= 0 && mat->texture < (int)scene.textures.size()
                ? &scene.textures[mat->texture] : nullptr;
        bool trans = (mat && mat->baseColor[3] < 0.996f) ||
                     (tex && tex->softAlphaRatio >= 0.05f) ||
                     (mat && mat->alphaBlend);
        SubRec r{off, (int)n, m.material, nVar,
                 {(float)(cx / n), (float)(cy / n), (float)(cz / n)}, trans};
        (trans ? transparent : opaque).push_back(r);
        off += (int)n;
    }
    if (out->verts8.empty()) return nullptr;

    // ---- 静态归一化/朝向已烘焙进顶点流 → 变体参数重置恒等(渲染侧
    //      VS (P-center)·scale 不再二次变换); 蒙皮恒1/0(根承担) ----
    for (auto& v : out->variants) {
        v.scale = 1.0f;
        v.center[0] = v.center[1] = v.center[2] = 0.0f;
    }

    // ---- 子网格表(不透明在前; 透明按z远→近 — 相机在+z, 远=z小先画;
    //      轨道姿态逐实例旋转下的排序近似, 单实例模型=查看器同序) ----
    std::sort(transparent.begin(), transparent.end(),
              [](const SubRec& a, const SubRec& b) {
                  return a.centroid[2] < b.centroid[2];
              });
    out->desc.submeshes.clear();
    out->desc.submeshes.reserve(opaque.size() + transparent.size());
    for (bool transPass : {false, true}) {
        const auto& list = transPass ? transparent : opaque;
        for (const SubRec& r : list) {
            gpuscene::BuildSubMesh b;
            b.vertexOffset = r.off;
            b.vertexCount = r.cnt;
            b.material = r.mat;
            b.centroid[0] = r.centroid[0];
            b.centroid[1] = r.centroid[1];
            b.centroid[2] = r.centroid[2];
            b.transparent = r.trans;
            out->desc.submeshes.push_back(b);
            out->variants[r.var].subs.push_back(
                (int)out->desc.submeshes.size() - 1);
        }
    }
    out->desc.verts8 = out->verts8.data();
    out->desc.vertexCount = (int)(out->verts8.size() / 8);
    out->desc.skin8 = out->skin8.empty() ? nullptr : out->skin8.data();
    out->desc.opaqueCount = (int)opaque.size();
    out->desc.materials.clear();
    for (const auto& fm : scene.materials) {
        gpuscene::BuildMaterial bm;
        memcpy(bm.baseColor, fm.baseColor, sizeof(bm.baseColor));
        bm.roughness = fm.roughness;
        bm.texture = fm.texture;
        bm.doubleSided = fm.doubleSided;
        bm.alphaMode = fm.alphaBlend ? 1 : (fm.alphaMask ? 2 : 0);
        bm.alphaMaskCutoff = fm.alphaMaskCutoff;
        out->desc.materials.push_back(bm);
    }
    out->desc.textures.clear();
    for (const auto& ft : scene.textures) {
        gpuscene::BuildTexture bt;
        bt.w = ft.w;
        bt.h = ft.h;
        bt.rgba = ft.rgba.data();
        bt.mipOffsets = ft.mipOffsets.data();
        bt.mipCount = ft.mipCount;
        out->desc.textures.push_back(bt);
    }
    out->desc.boundsCenter[0] = scene.boundsCenter.x;
    out->desc.boundsCenter[1] = scene.boundsCenter.y;
    out->desc.boundsCenter[2] = scene.boundsCenter.z;
    out->desc.boundsRadius = scene.boundsRadius;

    // (静态归一化参数已前置计算 — 顶点流烘焙消费)
    return out;
}

bool sceneModelCommit(int type, std::shared_ptr<SceneModelData> data) {
    if (!data) return false;
    auto asset = std::make_unique<SceneModelAsset>();
    asset->gpu = std::make_unique<gpuscene::SceneGpu>();
    asset->gpu->useMainDevice(true);   // 粒子渲染pass与主循环同设备同线程
    if (!asset->gpu->build(data->desc)) {
        dbgPrint("[scene_model] type=%d SceneGpu build失败 "
                 "(verts=%d subs=%zu tex=%zu)\n",
                 type, data->desc.vertexCount, data->desc.submeshes.size(),
                 data->desc.textures.size());
        return false;
    }
    // 清mesh库该类型残留(旧管线顶点流) — 否则meshCounts_>0时旧mesh pass
    // 与场景实例pass双绘(重导入/旧版本数据残留防御); 幂等空赋值+重传
    if (g_particleMeshes) {
        if (auto* m = g_particleMeshes->mutableMesh(type)) {
            if (!m->vertices.empty()) {
                *m = ParticleMesh{};
                requestMeshLibraryUpload();
            }
        }
    }
    asset->variants = std::move(data->variants);
    asset->skeletal = data->skeletal;
    store()[(int)type] = std::move(asset);
    dbgPrint("[scene_model] type=%d 统一管线资产就绪: verts=%d "
             "subs=%zu variants=%zu skeletal=%d\n",
             type, data->desc.vertexCount, data->desc.submeshes.size(),
             store()[(int)type]->variants.size(), data->skeletal ? 1 : 0);
    return true;
}

void sceneModelClear(int type) {
    auto& s = store();
    auto it = s.find(type);
    if (it != s.end()) {
        it->second->gpu->destroy();
        s.erase(it);
    }
}

SceneModelAsset* sceneModelOf(int type) {
    auto& s = store();
    auto it = s.find(type);
    return it == s.end() ? nullptr : it->second.get();
}

}  // namespace particles
