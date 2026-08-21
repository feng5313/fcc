#version 430 core
layout(local_size_x = 256) in;
struct Particle { vec4 posSize; vec4 velLife; vec4 rotation; vec4 angVel; vec4 typeColor; vec4 extra; };
layout(std430, binding=0) readonly buffer ParticleBuffer { Particle particles[]; };
layout(std430, binding=6) buffer MeshDrawIndices { uint meshIdx[]; };
uniform int uCount;      // 排序范围 (2的幂, 含哨兵)
uniform int uStage;      // bitonic 阶段 k (外层)
uniform int uPass;       // bitonic 子步 j (内层)
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= uint(uCount)) return;
    uint k = uint(uStage);
    uint j = uint(uPass);
    uint l = i ^ j;
    if (l <= i) return;
    bool ascending = (i & k) == 0u;
    uint ai = meshIdx[i];
    uint al = meshIdx[l];
    // #1618: t11云雾键=-z-1e6 恒小于其他类型 → 云雾沉到列表最前(最先绘制,在最底层)
    float ka = (ai == 0xffffffffu) ? 1e30
             : -particles[ai].posSize.z - ((uint(particles[ai].typeColor.x)==11u) ? 1e6 : 0.0);
    float kl = (al == 0xffffffffu) ? 1e30
             : -particles[al].posSize.z - ((uint(particles[al].typeColor.x)==11u) ? 1e6 : 0.0);
    if ((ka > kl) == ascending) {
        meshIdx[i] = al;
        meshIdx[l] = ai;
    }
}
