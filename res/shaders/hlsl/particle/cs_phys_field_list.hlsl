// ============================================================================
// [cs_phys_field_list.hlsl] 电场槽位紧凑索引表构建 (refine3项15 #3298)
// 物理8单元前独立dispatch: 遍历活窗口槽位, 电场粒子(type4+sv7+活)写入列表;
// 消费方 species/field.hlsl 经本列表SRV只扫有效槽位 — 消除每电场粒子
// O(N_f×N)全扫(≈100+MB/帧带宽)。计数经fieldCount[0]原子累加, 每帧ClearUAV重置。
// ============================================================================
#include "hlsl/particle/common/decl_structs.hlsl"

RWStructuredBuffer<Particle> particles : register(u0);
RWStructuredBuffer<uint> fieldList : register(u7);   // 临时占bioGrid槽u7
RWStructuredBuffer<uint> fieldCount : register(u6);  // [0]=计数(临时占waterEvents槽u6)
cbuffer FieldListParams : register(b2) {
    float4 fl;   // x=粒子池容量(越界守卫)
};

[numthreads(64,1,1)]
void CSMain(uint3 DTid : SV_DispatchThreadID){
    uint idx = DTid.x;
    if (idx >= (uint)fl.x) return;
    Particle p = particles[idx];
    if (p.velLife.w <= 0.0) return;                          // 死槽
    if (p.typeColor.x != 4.0 || p.typeColor.y != 49.0) return; // 电场type4+sv7(svSp4=7⇔y=49)
    uint slot;
    InterlockedAdd(fieldCount[0], 1u, slot);  // SM5全局函数形式(fxc不支持方法形式)
    fieldList[slot] = idx;
}
