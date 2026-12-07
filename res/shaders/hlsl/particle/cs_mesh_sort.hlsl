// cs_mesh_sort.glsl → HLSL (DX11 移植, 规范 docs/dx11-glsl2hlsl-spec.md)
// cs_mesh_sort — mesh pass bitonic 排序 CS
// UAV 局部表(规范2B): u0=particles(GL binding=0), u1=meshIdx(GL binding=6),
//                     u2=emitters(GL binding=3)
cbuffer MeshSortParams : register(b1)
{
    int uEmitterWindCount;
    float uViewAngle; // 回退: 无归属粒子 (特写/benchmark)
    int uCount;      // 排序范围 (2的幂, 含哨兵)
    int uStage;      // bitonic 阶段 k (外层)
    int uPass;       // bitonic 子步 j (内层)
    float3 _pad0;
    // 行为域别名表 — 家族A门控(动态类型按行为域归类, 与VS同源)
    // GLSL uint uBehaviorAlias[64] → uint4[16]打包(规范2C: int数组4个/reg)
    uint4 uBehaviorAlias[16];
}
// 等价 C++ struct (particle_dx11_bindings.h 收录):
// struct alignas(16) MeshSortParams {
//     int emitterWindCount; float viewAngle;            // 16B (r0)
//     int count; int stage; int pass; float pad0;       // 16B (r1)
//     uint32_t pad1[4];                                 // 16B (对齐位)
//     uint32_t behaviorAlias[64];                       // 256B (4个/reg)
// };
struct Particle { float4 posSize; float4 velLife; float4 rotation; float4 angVel; float4 typeColor; float4 extra; float4 extra2; float4 extra3; }; // extra2/extra3=扩展自定义状态槽(96B→128B)
RWStructuredBuffer<Particle> particles : register(u0);
RWStructuredBuffer<uint> meshIdx : register(u1);   // MeshDrawIndices(GL binding=6)
// 家族A(叶/瓣/蒲/纸/鸟/雹/昆虫/动态非鱼)排序键=环绕相机旋转后渲染深度
// (以场景中心为旋转中心、中心到相机距离cameraDist为半径旋转相机
// 位置, 镜头恒朝向中心 ≡ 世界绕中心刚体Rx(camPitchAng)而相机不动 — 严格等价,
// 见vs_particle_mesh视角块证明; vs已按此旋转pos) → 排序键必须与VS同键,
// 否则非默认视角下层序错乱(交叠粒子闪烁)。结构与uploadEmitterData严格一致。
struct EmitterGPU { float4 posShape, sizeDir, velParams, typeParams, lifeParams, emitParams, extraParams, dirCone, windEnv, lightParams, anisoParams, normalWind, emitShift, viewParams; };
RWStructuredBuffer<EmitterGPU> emitters : register(u2);   // EmitterSortBuffer(GL binding=3)

float meshDepthKey(uint ai) {
    float3 p = particles[ai].posSize.xyz;
    uint tp = uint(particles[ai].typeColor.x);
    uint tpa = min(tp, 63u);
    uint dom = uBehaviorAlias[tpa >> 2][tpa & 3];
    // 家族A = 行为域∉{6鱼,7雨,9电,10火,11云,12烟,14水花,15水波}
    // (VS旋转pos=相机旋转; 鱼/体积类VS不旋转pos → 键保持原-z)
    bool famA = !(dom==6u||dom==7u||dom==9u||dom==10u
               || dom==11u||dom==12u||dom==14u||dom==15u);
    // 鱼(域6): 环绕键=Rx(eff)后深度 — eff=θ−锚角, 锚角按类型默认
    // 视图推导(与VS/CS同源): 内置鱼群(原始type=6)默认va=0俯视→锚90° /
    // 动态鱼类别(behavior=6扩展)→锚0° / 特写展台→0; 水面鱼未动滑条(=0.5)
    // 强制t=0。默认eff=0≡-z原键。
    if(dom==6u){
        float t = uViewAngle;
        int emId = int(particles[ai].extra.y);
        float waterF = 0.0, cvwF = 0.0;
        if(emId >= 0 && emId < uEmitterWindCount){
            t = emitters[emId].viewParams.x;
            waterF = emitters[emId].viewParams.y;
            cvwF   = emitters[emId].viewParams.w;
        }
        if(cvwF > 0.5) return -p.z;                          // 特写展台: 附加角0
        if(waterF > 0.5 && abs(t - 0.5) < 0.001) t = 0.0;    // 水面鱼未动滑条=俯视
        t = clamp(t, 0.0, 1.0);
        float cpF = (t < 0.5) ? lerp(1.5708, 0.0, t*2.0)
                              : lerp(0.0, -1.5708, (t-0.5)*2.0);
        float anchorF = (tp == 6u) ? 1.5708 : 0.0;   // 内置鱼群俯视锚 / 动态鱼平视锚
        float effF = cpF - anchorF;
        return -(p.y*sin(effF) + p.z*cos(effF));
    }
    if(famA){
        // 与vs_particle_mesh视角块同源: per-emitter视角, 无归属回退uViewAngle;
        // 家族A无鱼/特写覆盖(那些仅fishVa分支) → 直接clamp+分段插值
        float t = uViewAngle;
        int emId = int(particles[ai].extra.y);
        if(emId >= 0 && emId < uEmitterWindCount)
            t = emitters[emId].viewParams.x;
        t = clamp(t, 0.0, 1.0);
        float ang = (t < 0.5) ? lerp(1.5708, 0.0, t*2.0)
                              : lerp(0.0, -1.5708, (t-0.5)*2.0);
        // 渲染深度 = pos经Rx(ang)旋转后的z分量(vs: z2=pos.y*sa+pos.z*ca)
        return -(p.y*sin(ang) + p.z*cos(ang));
    }
    // 云组键=-z-1e6 恒小于其他类型 → 云团沉到列表最前(最先绘制,在最底层)
    // (#2641)云雾并入烟雾: 云组=t11(不可达防御)+t12云组变体(texIdx<127:
    // 白云/乌云/蒸气/雾气/毒气); 烟组(texIdx≥127)保持-z普通键(smoke专批内排序)
    bool cloudSink = (tp==11u) || (tp==12u && particles[ai].typeColor.y < 127.0);
    return -p.z - (cloudSink ? 1e6 : 0.0);
}

// (#3119) 单组链内全排序: uStage=-1(仅host保证uCount<=256且单组dispatch时使用)。
// bitonic (k,j)网络在组内shared memory推进(GroupMemoryBarrier同步), 比较
// 交换序列与逐pass dispatch版逐元素相同(键=particles[]只读函数,网络序一致)
// → meshIdx[]输出位相同(构造性无损); 1次dispatch替代log2(padded)*(log2+1)/2次。
groupshared uint gsIdx[256];
groupshared float gsQ[256];

[numthreads(256,1,1)]
void CSMain(uint3 DTid : SV_DispatchThreadID)
{
    uint i = DTid.x;
    if (uStage < 0) {
        // 全排序模式: 装载[0,uCount) + 键量化一次(键为粒子id纯函数, 帧内不变)
        uint n = uint(uCount);
        if (i < n) {
            uint a = meshIdx[i];
            gsIdx[i] = a;
            float ka = (a == 0xffffffffu) ? 1e30 : meshDepthKey(a);
            gsQ[i] = floor(ka / 16.0);
        }
        GroupMemoryBarrierWithGroupSync();
        // 与逐pass版相同的(k,j)网络序; 过界线程仍参与屏障(屏障须全组一致)
        for (uint k = 2; k <= n; k <<= 1) {
            for (uint j = k >> 1; j > 0; j >>= 1) {
                if (i < n) {
                    uint l = i ^ j;
                    if (l > i) {
                        bool ascending = (i & k) == 0u;
                        uint ai = gsIdx[i];
                        uint al = gsIdx[l];
                        float qa = gsQ[i];
                        float ql = gsQ[l];
                        bool bFirst = (qa != ql) ? (ql < qa) : (al < ai);
                        if (bFirst == ascending) {
                            gsIdx[i] = al; gsIdx[l] = ai;
                            gsQ[i] = ql;   gsQ[l] = qa;
                        }
                    }
                }
                GroupMemoryBarrierWithGroupSync();
            }
        }
        if (i < n) meshIdx[i] = gsIdx[i];
        return;
    }
    if (i >= uint(uCount)) return;
    uint k = uint(uStage);
    uint j = uint(uPass);
    uint l = i ^ j;
    if (l <= i) return;
    bool ascending = (i & k) == 0u;
    uint ai = meshIdx[i];
    uint al = meshIdx[l];
    // z-fighting全局治理 — 两层机制:
    // ① band量化: 排序键按16px深度带粗化(floor(k/BAND)) — 物理湍流使粒子z
    //   持续微漂(随机游走), 连续键下两片重叠叶子的相对z每帧随机交叉→层序
    //   高频切换=疯狂闪烁。量化后: 深度差<16px的粒子(≈屏幕重叠粒子)锁定同一
    //   band→层序稳定; 真实分离(跨带)仍按深度序正确遮挡。band边界穿越是低频
    //   事件(需漂移16px), 观感=自然遮挡变化而非抖动。
    // ② id决胜: 同band内按槽位id(活粒子帧间恒定)决胜 → (band,id)构成全序 →
    //   bitonic排序输出与compact顺序无关的唯一确定结果 → 同band粒子帧间层序
    //   恒定, 闪烁根除。哨兵(key=1e30)量化后仍沉尾。
    const float BAND = 16.0;
    float ka = (ai == 0xffffffffu) ? 1e30 : meshDepthKey(ai);
    float kl = (al == 0xffffffffu) ? 1e30 : meshDepthKey(al);
    float qa = floor(ka / BAND);
    float ql = floor(kl / BAND);
    bool bFirst = (qa != ql) ? (ql < qa) : (al < ai);
    if (bFirst == ascending) {
        meshIdx[i] = al;
        meshIdx[l] = ai;
    }
}
