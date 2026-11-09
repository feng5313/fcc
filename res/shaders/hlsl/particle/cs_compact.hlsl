// cs_compact.glsl → HLSL (DX11 移植, 规范 docs/dx11-glsl2hlsl-spec.md)
// cs_compact — 活粒子分类紧凑 CS
// UAV 局部表(规范2B): u0=particles(GL binding=0), u1=meshIdx(GL binding=6),
//   u2=aliveCounter(GL binding=7), u3=bbIdx(GL binding=8),
//   u4=hailIdx(GL binding=9), u5=fishIdx(GL binding=10),
//   u6=flakeIdx(雪flake专属 — #2527: t8按变体拆flake/hail两列表)
//   u7=typeIdx(#2597 B1: per-mesh-type四域并置单buffer — D3D11 CS 5_0
//   UAV上限8个, 4列表不能独立UAV → bird[0,N)/insect[N,2N)/paper[2N,3N)/
//   smoke[3N,4N)并置, 域宽=uTypeDomStride(=maxParticles); draw/sort侧
//   CPU按FirstElement偏移建段视图, 与独立列表语义等价)
cbuffer CompactParams : register(b1)
{
    int uScanRange;
    // 雪flake变体判定: texIdx-uFlakeTexBase ∈ [0,uFlakeVarMax] = flake(billboard)
    // (#2527: 与VS flakeBB同式, CPU单源TEX_SNOWHAIL_BASE=82/3)
    int uFlakeTexBase;
    int uFlakeVarMax;
    int uTypeDomStride;   // #2597 B1: typeIdx四域并置的域宽(=maxParticles)
    // 行为域别名表(动态注册类型→内置行为管线; 默认identity)
    // GLSL uint uBehaviorAlias[64] → uint4[16]打包(规范2C: int数组4个/reg)
    uint4 uBehaviorAlias[16];
    // #2527 t8视域剔除矩形(粒子世界px, +Y上; .w<=.z=关):
    // 降水带随风外扩driftW, 带内屏外粒子恒不可见(粒子RT=图片AABB)却照付
    // draw实例成本 — 剔除后粒子回流视域1帧内重新入列(compact每帧重建)
    float4 uCullRect;
    int uCullOn;
    float3 _padCmp1;
}
// 等价 C++ struct (particle_dx11_bindings.h 收录):
// struct alignas(16) CompactParams {
//     int scanRange; int flakeTexBase; int flakeVarMax; int typeDomStride; // 16B
//     uint32_t behaviorAlias[64];                       // 256B (4个/reg)
//     float cullRect[4]; int cullOn; int pad2[3];       // 32B (#2527)
// };
struct Particle { float4 posSize; float4 velLife; float4 rotation; float4 angVel; float4 typeColor; float4 extra; float4 extra2; float4 extra3; }; // extra2/extra3=扩展自定义状态槽(96B→128B)
RWStructuredBuffer<Particle> particles : register(u0);
RWStructuredBuffer<uint> meshIdx : register(u1);   // MeshDrawIndices(GL binding=6)
RWStructuredBuffer<uint> bbIdx : register(u3);     // BbDrawIndices(GL binding=8)
RWStructuredBuffer<uint> hailIdx : register(u4);   // HailDrawIndices(GL binding=9) // #2527: t8实心变体(雹/陨石)mesh专属(不再计meshAlive)
RWStructuredBuffer<uint> fishIdx : register(u5);   // FishDrawIndices(GL binding=10) // t6鱼群专属(同冰雹理由)
RWStructuredBuffer<uint> flakeIdx : register(u6);  // FlakeDrawIndices // #2527: t8雪flake(hv0-3)billboard专属 — 6顶点/实例独立draw
// #2597 B1: per-mesh-type四域并置(内置t5鸟/t16虫/t3纸/t12烟) —
// 分类键=原始type t(非行为域tDom): 动态bh3/5/12/16(t≥19)继续按tDom
// 进meshIdx走mega-draw(VS -1剔除清单仅含内置id, 与#2527动态bh8同构)。
// 域序: [0]=bird(t5) [1]=insect(t16) [2]=paper(t3) [3]=smoke(t12) —
// 与C++段视图FirstElement偏移/kDomStrideBase同源(particle_system_dx11.cpp)
RWStructuredBuffer<uint> typeIdx : register(u7);
struct AliveCounter {   // GL binding=7
    uint meshAlive;   // [0] 合并mesh pass实例数 (残余: t0,1,2,11,17,18+动态域; #2527 t8/#2597 t3,5,12,16改走专属列表不计入)
    uint bbAlive;     // [1] billboard pass实例数 (t4,5,6,9,10,13)
    uint hailAlive;   // [2] 冰雹写深度pass实例数 (t8实心变体: 雹hv4-5/陨石hv6-9)
    uint fishAlive;   // [3] 鱼群专属pass实例数 (t6, 同时计入meshAlive)
    uint flakeAlive;  // [4] 雪flake billboard pass实例数 (t8 hv0-3) (#2527)
    uint birdAlive;   // [5] 鸟类专批实例数 (内置t5) (#2597 B1)
    uint insectAlive; // [6] 昆虫专批实例数 (内置t16, 含halo遍同列表) (#2597 B1)
    uint paperAlive;  // [7] 纸片专批实例数 (内置t3, Pass1a01真深度) (#2597 B1)
    uint smokeAlive;  // [8] 烟雾专批实例数 (内置t12) (#2597 B1)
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
    // #2527: 内置t8按变体拆flakeIdx(hv0-3 billboard, 6顶点/实例draw)/
    // hailIdx(hv4-9实心mesh)两专属列表, 不再进meshIdx — 合并pass(uCurrentType
    // =-1)VS显式剔除t8, meshIdx/bitonic排序/drawMeshPad_全为无谓成本(雪
    // I=1.0 ~15K活时显著)。动态behavior-8类型(t≠8)保持meshIdx原路径
    // (merged pass按真实type绘制, pass1a0 uCurrentType=8丢弃它们)。
    if (t == 8u) {
        // #2527 视域剔除: 降水粒子RT=图片AABB, 带外(风漂移/图上出生带)
        // 恒不可见 — 跳过入列(物理照常, 回流视域下帧compact重新入列)
        if (uCullOn != 0) {
            float2 pp = particles[idx].posSize.xy;
            if (pp.x < uCullRect.x || pp.x > uCullRect.z ||
                pp.y < uCullRect.y || pp.y > uCullRect.w)
                return;
        }
        // 变体判定与VS flakeBB同式: clamp(texIdx-82,0,9)<=3=flake
        // (texIdx域[82,91]; 随机变体发射器逐粒子混合落flake/hail)
        uint slot;
        bool flake = (clamp((int)particles[idx].typeColor.y - uFlakeTexBase,
                            0, 9) <= uFlakeVarMax);
        if (flake) {
            InterlockedAdd(aliveCounter[0].flakeAlive, 1u, slot);
            flakeIdx[slot] = idx;
        } else {
            InterlockedAdd(aliveCounter[0].hailAlive, 1u, slot);
            hailIdx[slot] = idx;
        }
        return;
    }
    uint ta = min(t, 63u);
    uint tDom = uBehaviorAlias[ta >> 2][ta & 3];
    // #2597 B1: 内置mesh大类per-type专属列表 — 分类键=原始type(非tDom),
    // 动态bh3/5/12/16(t≥19)不被截获(继续tDom匹配进meshIdx, mega-draw按
    // 真实type绘制; 与#2527 t8分流+动态bh8留meshIdx完全同构)。
    // 专属批draw顶点数=该类型变体表宽(不再取全池maxDraw), 实例数=专属
    // pad — mega-draw的VS调用从"全池×全局最大变体宽"缩减为各类型独立。
    if (t == 5u) {
        uint slot;
        InterlockedAdd(aliveCounter[0].birdAlive, 1u, slot);
        typeIdx[slot] = idx;
        return;
    }
    if (t == 16u) {
        uint slot;
        InterlockedAdd(aliveCounter[0].insectAlive, 1u, slot);
        typeIdx[uTypeDomStride + slot] = idx;
        return;
    }
    if (t == 3u) {
        uint slot;
        InterlockedAdd(aliveCounter[0].paperAlive, 1u, slot);
        typeIdx[2u * uTypeDomStride + slot] = idx;
        return;
    }
    // (#2641)云雾并入烟雾: 仅烟组变体(texIdx≥127: 热汽/酸雾/炊烟/黑烟/燃香)
    // 进t12烟雾专批(前景升腾烟); 云组变体(texIdx<127: 白云/乌云/蒸气/雾气/
    // 毒气=旧云雾)落到下方tDom==12u的mesh域(mega残+沉底键, 全类型最底层) —
    // 与#2527 t8 flake/hail变体分流同构
    if (t == 12u && particles[idx].typeColor.y >= 127.0) {
        uint slot;
        InterlockedAdd(aliveCounter[0].smokeAlive, 1u, slot);
        typeIdx[3u * uTypeDomStride + slot] = idx;
        return;
    }
    if (tDom==0u||tDom==1u||tDom==2u||tDom==3u||tDom==5u||tDom==6u||tDom==8u||tDom==11u||tDom==12u||tDom==16u||tDom==17u||tDom==18u) {
        uint slot;
        InterlockedAdd(aliveCounter[0].meshAlive, 1u, slot);
        meshIdx[slot] = idx;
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
