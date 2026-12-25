// ============================================================================
// [cs_phys_fish.hlsl] 物理单元fish: 物种运动块-鱼群(t6, 5段) (§4.1/§4.3.3)
// lua注入标记行(cs_fish_params/cs_fish_behavior)在f段内, 随本单元展开, 作用域不变;
// 注入变更→仅本单元重编(正是需求)。骨架标准顺序; 类型过滤t6。
// build-bump ocean-impact-phys7: 水线回角度模型
// build-bump ocean-impact-phys11: 导入模型触水改场景网格顶点
// ============================================================================
#include "hlsl/particle/physics/decl_core.hlsl"
#include "hlsl/particle/physics/decl_fw_alloc.hlsl"
#include "hlsl/particle/physics/decl_env_water.hlsl"
#include "hlsl/particle/common/bird_grid.hlsl"
    // 鱼域航点库(waterAt3等, 函数声明区) — f段主体依赖
#include "hlsl/particle/physics/species/fish/f0_wp_lib.hlsl"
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
    if(type!=6u) return;   // 类型过滤(重算头已得重映射后type) — 失败=不pack透传
    PS_KILL
    // --- 物种运动块: 鱼群(t6, 5段) ---
#include "hlsl/particle/physics/species/fish/f1_params_scan.hlsl"
#include "hlsl/particle/physics/species/fish/f2_waypoint_school.hlsl"
#include "hlsl/particle/physics/species/fish/f3_water_forces.hlsl"
#include "hlsl/particle/physics/species/fish/f4_seek_integrate.hlsl"
#include "hlsl/particle/physics/species/fish/f5_tail_slots.hlsl"
    PS_PACK
}
