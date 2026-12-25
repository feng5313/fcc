// ============================================================================
// [cs_phys_insect.hlsl] 物理单元insect: 物种运动块-昆虫(t16) (§4.1/§4.3.3)
// 无类型过滤(§5.2恒dispatch, 保留按需跳过接口); 片段顶层if守卫原文照跑。
// build-bump ocean-impact-phys7: 水线回角度模型
// build-bump ocean-impact-phys11: 导入模型触水改场景网格顶点
// ============================================================================
#include "hlsl/particle/physics/decl_core.hlsl"
#include "hlsl/particle/physics/decl_fw_alloc.hlsl"
#include "hlsl/particle/physics/decl_env_water.hlsl"
#include "hlsl/particle/common/bird_grid.hlsl"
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
    PS_KILL
    // --- 物种运动块: 昆虫(t16) ---
#include "hlsl/particle/physics/species/insect.hlsl"
    PS_PACK
}
