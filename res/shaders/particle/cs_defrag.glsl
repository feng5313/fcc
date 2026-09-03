#version 430 core
// ============================================================================
// cs_defrag.glsl — #1766-R6: 帧首 freeList 全量重建 (排水困境根治)
//
// 根因(fwprobe11 burstwatch): 雪崩期 alive→1M 把 csRange 抬到全池, 死槽入栈
// 含高索引条目; 退潮后窗口缩回~13k, freeList 顶部堆积百万条 cand<span 全被
// 丢弃的死条目 — pop 每次仅消化8条, 爆星 fwAllocStar 每帧只重试一次 → 悬停壳
// (pitch恒0)以末期 life<0.5s 状态每帧 5% 概率喷 crackle → "永不消失"。
//
// 方案: 每帧帧首(CPU清零 freeCount → 本CS扫描窗口内死槽原子游标入栈)全量重建
// freeList。此时上一帧 emit/physics 已 barrier 完成 = 粒子数据静态快照, 无并发
// 写 → 重建无竞态。orphan/死亡路径的 push(帧中)活一帧即被下帧重建替代, 无双
// 条目; 待回收槽(rotation.z>0)排除, 仍走 orphan 下帧回收一次入栈。
// 窗口扩大时新入窗死槽下帧重建自愈(killAll 后首帧重建=全量入栈)。
// 成本: uDefragRange/64 组 ≈ 正常1-20万线程0.1ms, 雪崩退潮期104万≈0.5ms一次性。
// ============================================================================
layout(local_size_x=64) in;
struct Particle{vec4 posSize,velLife,rotation,angVel,typeColor,extra;};
layout(std430,binding=0) readonly buffer ParticleBuffer{Particle particles[];};
layout(std430,binding=1) buffer FreeList{uint freeIndices[];};
// Counters 仅声明首成员 freeCount (offset 0, 与 cs_emit/cs_physics 同缓冲)
layout(std430,binding=2) buffer Counters{uint freeCount;};
uniform int uDefragRange;
void main(){
    uint idx = gl_GlobalInvocationID.x;
    if(idx >= uint(uDefragRange)) return;
    // 活槽跳过 (静态快照, 无撕裂读)
    if(particles[idx].velLife.w > 0.0) return;
    // 待回收槽(orphan标记 rotation.z>0): 下帧 orphan 路径归还配额+入栈一次,
    // 此处排除防双条目
    if(particles[idx].rotation.z > 0.0) return;
    uint slot = atomicAdd(freeCount, 1u);
    freeIndices[slot] = idx;
}
