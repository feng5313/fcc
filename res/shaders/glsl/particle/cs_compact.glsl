#version 430 core
layout(local_size_x = 64) in;
struct Particle { vec4 posSize; vec4 velLife; vec4 rotation; vec4 angVel; vec4 typeColor; vec4 extra; vec4 extra2; vec4 extra3; }; // extra2/extra3=扩展自定义状态槽(96B→128B)
layout(std430, binding=0) buffer ParticleBuffer { Particle particles[]; };
layout(std430, binding=6) buffer MeshDrawIndices { uint meshIdx[]; };
layout(std430, binding=8) buffer BbDrawIndices { uint bbIdx[]; };
layout(std430, binding=9) buffer HailDrawIndices { uint hailIdx[]; }; // t8专属(排序后meshIdx顺序≠分类顺序, 冰雹深度pass需专属列表)
layout(std430, binding=10) buffer FishDrawIndices { uint fishIdx[]; }; // t6鱼群专属(同冰雹理由)
layout(std430, binding=7) buffer AliveCounter {
    uint meshAlive;   // [0] 合并mesh pass实例数 (t0,1,2,3,11,12,16)
    uint bbAlive;     // [1] billboard pass实例数 (t4,5,6,9,10,13)
    uint hailAlive;   // [2] 冰雹写深度pass实例数 (t8, 同时计入meshAlive)
    uint fishAlive;   // [3] 鱼群专属pass实例数 (t6, 同时计入meshAlive)
};
uniform int uScanRange;
// 行为域别名表(动态注册类型→内置行为管线; 默认identity)
uniform uint uBehaviorAlias[64];
void main() {
    uint idx = gl_GlobalInvocationID.x;
    if (idx >= uint(uScanRange)) return;
    float life = particles[idx].velLife.w;
    if (life <= 0.0) return;
    uint t = uint(particles[idx].typeColor.x);
    // t5飞鸟走mesh pass
    // t6鱼群走mesh pass (vs_particle.glsl已把t6从billboard剔除, 留bb会两头落空→鱼不可见)
    // 动态类型: 按行为域查表分类 — 动态注册类型(register_type
    // behavior=X)自动进入X的pass列表(mesh/billboard/hail/fish), 零硬编码
    // 17=静态mesh域(自注册模型): 合并mesh pass, 无家族形变/无视角旋转
    uint tDom = uBehaviorAlias[min(t, 63u)];
    if (tDom==0u||tDom==1u||tDom==2u||tDom==3u||tDom==5u||tDom==6u||tDom==8u||tDom==11u||tDom==12u||tDom==16u||tDom==17u) {
        uint slot = atomicAdd(meshAlive, 1u);
        meshIdx[slot] = idx;
        if (tDom == 8u) {          // 冰雹写深度pass专属列表
            uint hslot = atomicAdd(hailAlive, 1u);
            hailIdx[hslot] = idx;
        }
        if (tDom == 6u) {          // 鱼类专属pass列表(内置鱼群+动态鱼类别)
            uint fslot = atomicAdd(fishAlive, 1u);
            fishIdx[fslot] = idx;
        }
    } else if (tDom==4u||tDom==9u||tDom==10u||tDom==13u) {
        uint slot = atomicAdd(bbAlive, 1u);
        bbIdx[slot] = idx;
    }
}
