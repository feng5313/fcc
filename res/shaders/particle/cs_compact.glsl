#version 430 core
layout(local_size_x = 64) in;
struct Particle { vec4 posSize; vec4 velLife; vec4 rotation; vec4 angVel; vec4 typeColor; vec4 extra; };
layout(std430, binding=0) readonly buffer ParticleBuffer { Particle particles[]; };
layout(std430, binding=6) buffer MeshDrawIndices { uint meshIdx[]; };
layout(std430, binding=8) buffer BbDrawIndices { uint bbIdx[]; };
layout(std430, binding=9) buffer HailDrawIndices { uint hailIdx[]; }; // v58: t8专属(排序后meshIdx顺序≠分类顺序, 冰雹深度pass需专属列表)
layout(std430, binding=10) buffer FishDrawIndices { uint fishIdx[]; }; // #1699: t6鱼群专属(同冰雹理由)
layout(std430, binding=7) buffer AliveCounter {
    uint meshAlive;   // [0] 合并mesh pass实例数 (t0,1,2,3,11,12,16)
    uint bbAlive;     // [1] billboard pass实例数 (t4,5,6,9,10,13)
    uint hailAlive;   // [2] 冰雹写深度pass实例数 (t8, 同时计入meshAlive)
    uint fishAlive;   // [3] #1699 鱼群专属pass实例数 (t6, 同时计入meshAlive)
};
uniform int uScanRange;
void main() {
    uint idx = gl_GlobalInvocationID.x;
    if (idx >= uint(uScanRange)) return;
    float life = particles[idx].velLife.w;
    if (life <= 0.0) return;
    uint t = uint(particles[idx].typeColor.x);
    // #1679: t5飞鸟改走mesh pass (原萤火虫billboard已并入火星t4)
    // #1699: t6鱼群改走mesh pass (vs_particle.glsl已把t6从billboard剔除, 留bb会两头落空→鱼不可见!)
    if (t==0u||t==1u||t==2u||t==3u||t==5u||t==6u||t==8u||t==11u||t==12u||t==16u) {
        uint slot = atomicAdd(meshAlive, 1u);
        meshIdx[slot] = idx;
        if (t == 8u) {              // v58: 冰雹写深度pass专属列表
            uint hslot = atomicAdd(hailAlive, 1u);
            hailIdx[hslot] = idx;
        }
        if (t == 6u) {              // #1699: 鱼群专属pass列表
            uint fslot = atomicAdd(fishAlive, 1u);
            fishIdx[fslot] = idx;
        }
    } else if (t==4u||t==9u||t==10u||t==13u) {
        uint slot = atomicAdd(bbAlive, 1u);
        bbIdx[slot] = idx;
    }
}
