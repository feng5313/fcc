// skin_gpu.cpp — 把 FbxSceneData 的骨骼关键帧收成 GPU 资产, 并装入粒子系统。
#include "skin_gpu.h"

#include "particle_system.h"
#include "../fbx_model.h"

#include <algorithm>
#include <cstring>

namespace particles {

static void setCols(float dst[4][4], const fbxm::Mat4& m) {
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r)
            dst[c][r] = m.m[c * 4 + r];
}

void skinRootFromBounds(float cx, float cy, float cz, float scale,
                        int yawQuarters, bool flipY, float out[16]) {
    int q = ((yawQuarters % 4) + 4) % 4;
    float ca = (q & 1) ? 0.f : 1.f;
    float sa = (q == 1) ? 1.f : (q == 3) ? -1.f : 0.f;
    float sy = flipY ? -scale : scale;
    float c0x = ca * scale, c0z = -sa * scale;
    float c2x = sa * scale, c2z = ca * scale;
    out[0] = c0x; out[1] = 0; out[2] = c0z; out[3] = 0;
    out[4] = 0; out[5] = sy; out[6] = 0; out[7] = 0;
    out[8] = c2x; out[9] = 0; out[10] = c2z; out[11] = 0;
    out[12] = -(c0x * cx + c2x * cz);
    out[13] = -(sy * cy);
    out[14] = -(c0z * cx + c2z * cz);
    out[15] = 1;
}

bool buildGpuSkinAsset(const fbx::FbxSceneData& scene, GpuSkinAsset& out) {
    out = GpuSkinAsset{};
    const int N = (int)scene.nodes.size();
    const int M = (int)scene.meshes.size();
    if (N <= 0 || N > kSkinMaxNodes) return false;
    if (N + M <= 0 || N + M > kSkinMaxMatrices) return false;
    out.nodeCount = N;
    out.meshCount = M;
    out.matrixCount = N + M;
    out.nodes.resize((size_t)N);
    for (int i = 0; i < N; ++i) {
        const fbx::FbxNode& n = scene.nodes[(size_t)i];
        SkinNodeGpu& g = out.nodes[(size_t)i];
        g.parent = n.parent;
        g.flags = (n.isBone ? 1 : 0) | (n.isMeshNode ? 2 : 0);
        g.bindT[0] = n.bindPos.x; g.bindT[1] = n.bindPos.y; g.bindT[2] = n.bindPos.z;
        g.bindR[0] = n.bindRot.x; g.bindR[1] = n.bindRot.y;
        g.bindR[2] = n.bindRot.z; g.bindR[3] = n.bindRot.w;
        g.bindS[0] = n.bindScale.x; g.bindS[1] = n.bindScale.y; g.bindS[2] = n.bindScale.z;
        setCols(g.g2b, n.geometryToBone);
        setCols(g.invBind, fbxm::mat4Invert(n.bindNodeWorld));
    }
    out.meshes.resize((size_t)M);
    for (int i = 0; i < M; ++i) {
        const fbx::FbxMesh& m = scene.meshes[(size_t)i];
        SkinMeshGpu& g = out.meshes[(size_t)i];
        g.node = m.node;
        g.weighted = (m.skinned && !m.boneIdx.empty()) ? 1 : 0;
        setCols(g.g2w, m.geometryToWorld);
    }
    int cursor = 0;
    out.keys.reserve((size_t)std::max(N, 1) * 12);
    for (const fbx::FbxAnimClip& clip : scene.animations) {
        if (clip.frameCount <= 0 || clip.tX.size() < (size_t)clip.frameCount * (size_t)N)
            continue;
        SkinClipGpu c;
        c.frame0 = cursor;
        c.frameCount = clip.frameCount;
        c.duration = (float)clip.duration;
        c.fps = clip.fps > 1e-3f ? clip.fps : 30.f;
        out.clips.push_back(c);
        for (int f = 0; f < clip.frameCount; ++f) {
            for (int n = 0; n < N; ++n) {
                size_t o = (size_t)f * (size_t)N + (size_t)n;
                float k[12] = {
                    clip.tX[o], clip.tY[o], clip.tZ[o], 0,
                    clip.qX[o], clip.qY[o], clip.qZ[o], clip.qW[o],
                    clip.sX[o], clip.sY[o], clip.sZ[o], 0};
                out.keys.insert(out.keys.end(), k, k + 12);
            }
        }
        cursor += clip.frameCount;
    }
    if (out.clips.empty()) {
        SkinClipGpu c;
        c.fps = 30;
        out.clips.push_back(c);
    }
    return out.valid();
}

void publishGpuSkin(int type, const GpuSkinAsset* asset, const float root[16],
                    bool autoPlay) {
    if (g_particleSystem) g_particleSystem->setGpuSkin(type, asset, root, autoPlay);
    if (g_particleSystemFS) g_particleSystemFS->setGpuSkin(type, asset, root, autoPlay);
}

void publishGpuSkinTime(int type, int clip, float timeSec, bool loop) {
    if (g_particleSystem) g_particleSystem->setGpuSkinTime(type, clip, timeSec, loop);
    if (g_particleSystemFS) g_particleSystemFS->setGpuSkinTime(type, clip, timeSec, loop);
}

} // namespace particles
