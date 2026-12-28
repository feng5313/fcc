// ============================================================================
// [cs_phys_mid.hlsl] 物理单元mid: 阶段5旋转气动力矩+阶段6寿命/地面碰撞 (§4.1)
// 全类型通过(c1/c2通用段); c2陨石爆裂子粒子=fwAllocChild共享数据直写(原子§4.5)。
// 流星仅按速度对齐，不按剩余寿命减速。
// 触水事件记录可见接触点的水域 UV；薄片波能由法向动能给出。
#define WATER_CONTACT_CS 1
float perlin3D(float3 p);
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
    // --- 阶段5: 旋转气动力矩+旋转积分 (物种排除表) ---
#include "hlsl/particle/physics/body/c1_torque_rotate.hlsl"
    // --- 阶段6: 寿命/清除脉冲/地面碰撞(含陨石爆裂子粒子) ---
#include "hlsl/particle/physics/body/c2_life_ground.hlsl"
    PS_PACK
}
