// ============================================================================
// [cs_phys_post.hlsl] 物理单元post: 阶段7像素碰撞/阶段8越界回收/阶段9死亡写回 (§4.1)
// 终端单元: 无pack — d3写回particles buffer=共享数据直写(epoch守卫用ep0 unpack值,
// §4.5帧首快照禁重读); d3内部return=终点语义; isVolWx经RECOMPUTE纯派生获得(值≡vol段值),
// sparkPin4/ep0经UNPACK提供。
// ============================================================================
// build-bump 2919-20: shader缓存键=FNV(入口源文本), 改 physics/species/field.hlsl 须递增本行才重编
// build-bump ocean-impact-phys7: 水线回角度模型
// build-bump ocean-impact-phys11: 导入模型触水改场景网格顶点
// (#3298 refine3项15) 电场索引表SRV: t51=槽位idx列表, t52=append计数(counter缓冲)
StructuredBuffer<uint> fieldList : register(t51);
StructuredBuffer<uint> fieldListCount : register(t52);

#include "hlsl/particle/physics/decl_core.hlsl"
    // 烟花子粒子分配器(星尘分配, d3消费)
#include "hlsl/particle/physics/decl_fw_alloc.hlsl"
    // 碰撞/水域mask/生物网格声明 + common库(d1像素碰撞依赖)
#include "hlsl/particle/physics/decl_env_water.hlsl"
#include "hlsl/particle/common/bird_grid.hlsl"
#include "hlsl/particle/physics/species/fish/f0_wp_lib.hlsl"   // d2引用waterAt3(公共依赖§注)
#include "hlsl/particle/physics/noise_bolt.hlsl"
#include "hlsl/particle/physics/phys_state.hlsl"

[numthreads(64,1,1)]
void CSMain(uint3 DTid : SV_DispatchThreadID,
            uint3 Gid : SV_GroupID,
            uint  GI  : SV_GroupIndex){
    PS_DECLARE
    PS_GATE
    PS_UNPACK
    PS_RECOMPUTE
    PS_KILL
    // --- 阶段7: 近地减速/背景像素碰撞 ---
#include "hlsl/particle/physics/body/d1_postcollide.hlsl"
    // --- 阶段8: 越界回收判定 ---
#include "hlsl/particle/physics/body/d2_oob_recycle.hlsl"
    // --- (#2919) 电场(流光sv7): 能量充能/电离放电/正负贯通 (改p, 随d3守卫写回落盘) ---
#include "hlsl/particle/physics/species/field.hlsl"
    // --- 阶段9: 死亡路径/昆虫星尘/存活写回(epoch守卫) ---
#include "hlsl/particle/physics/body/d3_death_writeback.hlsl"
    // 终端无PS_PACK(d3=共享数据直写终点)
}
