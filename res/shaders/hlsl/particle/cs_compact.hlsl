// cs_compact.glsl → HLSL (DX11 移植, 规范 docs/dx11-glsl2hlsl-spec.md)
// cs_compact — 活粒子分类紧凑 CS
// UAV 局部表(规范2B): u0=particles(GL binding=0), u1=meshIdx(GL binding=6),
//   u2=aliveCounter(GL binding=7), u3=bbIdx(GL binding=8),
//   u4=hailIdx(GL binding=9), u5=fishIdx(GL binding=10)
cbuffer CompactParams : register(b1)
{
    int uScanRange;
    // 行为域别名表(动态注册类型→内置行为管线; 默认identity)
    // GLSL uint uBehaviorAlias[64] → uint4[16]打包(规范2C: int数组4个/reg)
    uint4 uBehaviorAlias[16];
}
// 等价 C++ struct (particle_dx11_bindings.h 收录):
// struct alignas(16) CompactParams {
//     int scanRange; uint32_t pad[3];                   // 16B
//     uint32_t behaviorAlias[64];                       // 256B (4个/reg)
// };
struct Particle { float4 posSize; float4 velLife; float4 rotation; float4 angVel; float4 typeColor; float4 extra; float4 extra2; float4 extra3; }; // extra2/extra3=扩展自定义状态槽(96B→128B)
RWStructuredBuffer<Particle> particles : register(u0);
RWStructuredBuffer<uint> meshIdx : register(u1);   // MeshDrawIndices(GL binding=6)
RWStructuredBuffer<uint> bbIdx : register(u3);     // BbDrawIndices(GL binding=8)
RWStructuredBuffer<uint> hailIdx : register(u4);   // HailDrawIndices(GL binding=9) // t8专属(排序后meshIdx顺序≠分类顺序, 冰雹深度pass需专属列表)
RWStructuredBuffer<uint> fishIdx : register(u5);   // FishDrawIndices(GL binding=10) // t6鱼群专属(同冰雹理由)
struct AliveCounter {   // GL binding=7
    uint meshAlive;   // [0] 合并mesh pass实例数 (t0,1,2,3,11,12,16)
    uint bbAlive;     // [1] billboard pass实例数 (t4,5,6,9,10,13)
    uint hailAlive;   // [2] 冰雹写深度pass实例数 (t8, 同时计入meshAlive)
    uint fishAlive;   // [3] 鱼群专属pass实例数 (t6, 同时计入meshAlive)
};
RWStructuredBuffer<AliveCounter> aliveCounter : register(u2);

[numthreads(64,1,1)]
void CSMain(uint3 DTid : SV_DispatchThreadID)
{
    uint idx = DTid.x;
    if (idx >= uint(uScanRange)) return;
    float life = particles[idx].velLife.w;
    if (life <= 0.0) return;
    uint t = uint(particles[idx].typeColor.x);
    // t5飞鸟走mesh pass
    // t6鱼群走mesh pass (vs_particle.glsl已把t6从billboard剔除, 留bb会两头落空→鱼不可见)
    // 动态类型: 按行为域查表分类 — 动态注册类型(register_type
    // behavior=X)自动进入X的pass列表(mesh/billboard/hail/fish), 零硬编码
    // ⚠17/18=域id与particle_system.h强耦合: 17=泡泡(内置, mesh quad),
    // 18=静态mesh域(kBehaviorStaticMesh=ParticleType::Count; Bubble加入后
    // Count 17→18, 此处旧17即静态域残留 — 内置再增类须同步+1!)
    uint ta = min(t, 63u);
    uint tDom = uBehaviorAlias[ta >> 2][ta & 3];
    if (tDom==0u||tDom==1u||tDom==2u||tDom==3u||tDom==5u||tDom==6u||tDom==8u||tDom==11u||tDom==12u||tDom==16u||tDom==17u||tDom==18u) {
        uint slot;
        InterlockedAdd(aliveCounter[0].meshAlive, 1u, slot);
        meshIdx[slot] = idx;
        if (tDom == 8u) {          // 冰雹写深度pass专属列表
            uint hslot;
            InterlockedAdd(aliveCounter[0].hailAlive, 1u, hslot);
            hailIdx[hslot] = idx;
        }
        if (tDom == 6u) {          // 鱼类专属pass列表(内置鱼群+动态鱼类别)
            uint fslot;
            InterlockedAdd(aliveCounter[0].fishAlive, 1u, fslot);
            fishIdx[fslot] = idx;
        }
    } else if (tDom==4u||tDom==9u||tDom==10u||tDom==13u) {
        uint slot;
        InterlockedAdd(aliveCounter[0].bbAlive, 1u, slot);
        bbIdx[slot] = idx;
    }
}
