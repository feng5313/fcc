// cs_defrag.glsl → HLSL (DX11 移植, 规范 docs/dx11-glsl2hlsl-spec.md)
// ============================================================================
// cs_defrag — 帧首 freeList 全量重建
//
// 每帧帧首(CPU清零 freeCount/maxLiveSlot/liveCount → 本CS扫描窗口)重建
// freeList+收集窗口安全下限。此时上一帧 emit/physics 已 barrier 完成 = 粒子数据
// 静态快照, 无并发写 → 重建无竞态。orphan/死亡路径的 push(帧中)活一帧即被下帧
// 重建替代, 无双条目; 待回收槽(rotation.z>0)排除入栈, 仍走 orphan 下帧回收一次。
// 窗口治理三要点:
//   ① liveCount真活数 — 不用 max-free 伪active(窗外死槽被当"活"→窗口被反馈
//     钉在假平衡, 回落永远赢不了 → 槽泄漏+高索引壳弹冻结=停止发射)
//   ② 窗口不得低于最大活索引: maxLiveSlot安全下限(emit分配侧同记) —
//     否则冻结群随窗口摆动整批隐现=同步频闪
//   ③ 死槽按预算低索引入栈(uDefragBudget): 分配聚集低索引 → 最大活索引随
//     粒子消亡自然回落, 窗口才能真缩(全量乱序入栈=分配散布全窗, 窗口钉高位)
// ============================================================================
// UAV 局部表(规范2B): u0=particles(GL binding=0), u1=freeList(GL binding=1),
//                     u2=counters(GL binding=2)
cbuffer DefragParams : register(b1)
{
    int uDefragRange;
    // 死槽入栈预算 — 高位死槽不入栈 → 分配聚集低索引 → 最大活索引随
    // 粒子消亡自然回落, 窗口才能真缩(全量入栈=乱序, 分配散布全窗, 窗口永钉高位)
    int uDefragBudget;
    int2 _pad0;
}
// 等价 C++ struct (particle_dx11_bindings.h 收录):
// struct alignas(16) DefragParams {
//     int defragRange; int defragBudget; int pad[2];     // 16B
// };
struct Particle { float4 posSize, velLife, rotation, angVel, typeColor, extra, extra2, extra3; }; // extra2/extra3=扩展自定义状态槽(96B→128B)
RWStructuredBuffer<Particle> particles : register(u0);
RWStructuredBuffer<uint> freeIndices : register(u1); // FreeList(GL binding=1)
// Counters 布局对齐主Counters(cs_physics: [0]freeCount...[80]fwKindAlive末)
// — [81]/[82]为本CS专属产出, CPU每帧帧首清零
struct DefragCounters {
    uint freeCount;     // [0]
    uint _rsv[80];      // [1..80] aliveCount..fwKindAlive (emitterAlive为64)
    uint maxLiveSlot;   // [81] 窗口内最大 活/待回收 槽索引 → 窗口回落安全下限
    uint liveCount;     // [82] 窗口内真实活粒子数 → 替代 max-free 伪active
};
RWStructuredBuffer<DefragCounters> counters : register(u2);

[numthreads(64,1,1)]
void CSMain(uint3 DTid : SV_DispatchThreadID)
{
    uint idx = DTid.x;
    if (idx >= uint(uDefragRange)) return;
    if (particles[idx].velLife.w > 0.0) {
        InterlockedMax(counters[0].maxLiveSlot, idx);  // 活槽: 窗口回落不得低于它
        InterlockedAdd(counters[0].liveCount, 1u);
        return;
    }
    if (particles[idx].rotation.z > 0.0) {  // orphan待回收: 需下帧在窗内归还配额
        InterlockedMax(counters[0].maxLiveSlot, idx);
        return;
    }
    // 预算外死槽不入栈 (freeList每帧重建, 无损; 高位槽待窗口回落后自然覆盖)
    if (int(idx) >= uDefragBudget) return;
    uint slot;
    InterlockedAdd(counters[0].freeCount, 1u, slot);
    freeIndices[slot] = idx;
}
