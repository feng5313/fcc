#version 430 core
// ============================================================================
// cs_defrag.glsl — #1766-R6: 帧首 freeList 全量重建 (排水困境根治)
//
// 根因(fwprobe11 burstwatch): 雪崩期 alive→1M 把 csRange 抬到全池, 死槽入栈
// 含高索引条目; 退潮后窗口缩回~13k, freeList 顶部堆积百万条 cand<span 全被
// 丢弃的死条目 — pop 每次仅消化8条, 爆星 fwAllocStar 每帧只重试一次 → 悬停壳
// (pitch恒0)以末期 life<0.5s 状态每帧 5% 概率喷 crackle → "永不消失"。
//
// 方案: 每帧帧首(CPU清零 freeCount/maxLiveSlot/liveCount → 本CS扫描窗口)重建
// freeList+收集窗口安全下限。此时上一帧 emit/physics 已 barrier 完成 = 粒子数据
// 静态快照, 无并发写 → 重建无竞态。orphan/死亡路径的 push(帧中)活一帧即被下帧
// 重建替代, 无双条目; 待回收槽(rotation.z>0)排除入栈, 仍走 orphan 下帧回收一次。
// #1766-R10(fwprobe16 STUCK实证): 旧版三处结构性缺陷 —
//   ① active=max-free 伪计数: 窗外死槽全被当"活" → 窗口被反馈钉在~700k假平衡,
//     8192/帧回落永远赢不了 → 30万+槽泄漏+高索引壳弹冻结(配额泄漏=停止发射)
//   ② 窗口可低于最大活索引: 冻结群随窗口摆动整批隐现=同步频闪
//   ③ 全量乱序入栈: 分配散布全窗, 最大活索引≈窗口顶, 窗口缩不下去
// 修复: liveCount真活数(替active) + maxLiveSlot安全下限(emit分配侧同记) +
//       uDefragBudget低索引聚集(窗口可自然回落)
// ============================================================================
layout(local_size_x=64) in;
struct Particle{vec4 posSize,velLife,rotation,angVel,typeColor,extra,extra2,extra3;}; // #1940: extra2/extra3=扩展自定义状态槽(96B→128B)
layout(std430,binding=0) buffer ParticleBuffer{Particle particles[];};
layout(std430,binding=1) buffer FreeList{uint freeIndices[];};
// Counters 布局对齐主Counters(cs_physics: [0]freeCount...[80]fwKindAlive末)
// — [81]/[82]为本CS专属产出, CPU每帧帧首清零
layout(std430,binding=2) buffer Counters{
    uint freeCount;     // [0]
    uint _rsv[80];      // [1..80] aliveCount..fwKindAlive (emitterAlive已扩64, #1873)
    uint maxLiveSlot;   // [81] 窗口内最大 活/待回收 槽索引 → 窗口回落安全下限
    uint liveCount;     // [82] 窗口内真实活粒子数 → 替代 max-free 伪active
};
uniform int uDefragRange;
// #1766-R10: 死槽入栈预算 — 高位死槽不入栈 → 分配聚集低索引 → 最大活索引随
// 粒子消亡自然回落, 窗口才能真缩(全量入栈=乱序, 分配散布全窗, 窗口永钉高位)
uniform int uDefragBudget;
void main(){
    uint idx = gl_GlobalInvocationID.x;
    if(idx >= uint(uDefragRange)) return;
    if(particles[idx].velLife.w > 0.0){
        atomicMax(maxLiveSlot, idx);      // 活槽: 窗口回落不得低于它
        atomicAdd(liveCount, 1u);
        return;
    }
    if(particles[idx].rotation.z > 0.0){  // orphan待回收: 需下帧在窗内归还配额
        atomicMax(maxLiveSlot, idx);
        return;
    }
    // 预算外死槽不入栈 (freeList每帧重建, 无损; 高位槽待窗口回落后自然覆盖)
    if(int(idx) >= uDefragBudget) return;
    uint slot = atomicAdd(freeCount, 1u);
    freeIndices[slot] = idx;
}
