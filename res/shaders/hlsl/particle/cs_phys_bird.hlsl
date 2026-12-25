// ============================================================================
// [cs_phys_bird.hlsl] 物理单元bird: 物种运动块-飞鸟(t5) (§4.1/§4.3.3)
// 骨架标准顺序(§phys_state): DECLARE→GATE→UNPACK→RECOMPUTE→类型过滤→KILL→片段→PACK
// (与fish/insect段间零数据依赖§2.4 — sT/pxS/memberN/spacing同名局部已逐一排除)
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
    if(type!=5u) return;   // 类型过滤(重算头已得重映射后type) — 失败=不pack透传
    PS_KILL
    // --- 物种运动块: 飞鸟(t5) ---
#include "hlsl/particle/physics/species/bird.hlsl"
    PS_PACK
}
