// ============================================================================
// [cs_phys_fw.hlsl] 物理单元fw: 物种烟花(t13, 自管物理全接管) (§4.1)
// 双读撕裂防护(fireworks:12-14)原文保留; return=不pack → alive维持KILL置0值
// → light/post跳过 ≡原"return跳过后续"语义(§4.3.3/§4.5)。
// build-bump ocean-impact-phys7: 水线回角度模型
// build-bump ocean-impact-phys11: 导入模型触水改场景网格顶点
// ============================================================================
#include "hlsl/particle/physics/decl_core.hlsl"
    // 烟花子粒子分配器(本单元主体依赖: 拖尾/爆星分配子槽)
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
    // --- 物种: 烟花(t13, 自管物理全接管) ---
#include "hlsl/particle/physics/species/fireworks.hlsl"
    PS_PACK   // 撕裂return路径不到此处(alive=0已持久化→light/post跳过✓)
}
