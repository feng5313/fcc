// ============================================================================
// [cs_phys_light.hlsl] 物理单元light: 物种闪电领袖粒子(t9) (§4.1)
// 全类型通过(片段顶层if守卫原文照跑); 整条电弧由FS SDF绘制, CS只管领袖生长。
// ============================================================================
#include "hlsl/particle/physics/decl_core.hlsl"
#include "hlsl/particle/physics/decl_fw_alloc.hlsl"
#include "hlsl/particle/physics/decl_env_water.hlsl"
#include "hlsl/particle/common/bird_grid.hlsl"
#include "hlsl/particle/physics/species/fish/f0_wp_lib.hlsl"
    // 3D噪声库 + 闪电路径点(本单元主体依赖)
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
    // --- 物种: 闪电领袖粒子(t9) ---
#include "hlsl/particle/physics/species/lightning.hlsl"
    PS_PACK
}
