// ============================================================================
// [cs_phys_vol.hlsl] 物理单元vol: 物种体积物理-火焰(t10)/云雾(t11)/烟雾(t12) (§4.1)
// 全类型通过(片段顶层守卫照跑); isVolWx=纯派生归重算组§4.3.2—本单元用CORE宏版
// (片段:7原文自声明+赋值, 铁律零修改); post经自身RECOMPUTE派生消费(值恒等价).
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
    PS_DECLARE_CORE
    PS_GATE
    PS_UNPACK
    PS_RECOMPUTE_CORE
    PS_KILL
    // --- 物种体积物理: 火焰(t10)/云雾(t11)/烟雾(t12) ---
#include "hlsl/particle/physics/species/fire_smoke_cloud.hlsl"
    PS_PACK
}
