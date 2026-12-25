// ============================================================================
// [cs_phys_pre.hlsl] 物理单元pre: 回收/钉住/类型参数/泡泡破裂/通用力/气动积分 (§4.1)
// 本单元=生产者: CSMain体=b1..b4片段原文(共享声明区自声明全部pack字段),
// 首行physState置0覆盖全部return路径(窗口越界/死亡回收/钉住) → 下游跳过≡原语义;
// 正常结束PS_PACK展开写回(alive=1)。§4.3.3协议。
// ============================================================================
// build-bump 2919-8: shader磁盘缓存键=FNV(入口源文本), 改 body/b2_type_params.hlsl 须递增本行才重编
// build-bump ocean-impact-phys9: 器物入水哨兵改 extra3.w
// 空中薄片采用隐式阻力，漂浮后向 mid 传递水平风力。

#include "hlsl/particle/physics/decl_core.hlsl"
#include "hlsl/particle/common/plant_shape.hlsl"
    // 烟花子粒子分配器(供拖尾/爆星/星尘/陨石爆裂分配子槽)
#include "hlsl/particle/physics/decl_fw_alloc.hlsl"
    // 碰撞/水域mask/生物网格声明 + common库
#include "hlsl/particle/physics/decl_env_water.hlsl"
    // 鸟群专用空间哈希网格(#2327 v10, 复用bioBuf尾区) — b1回收调用birdGridRelease
#include "hlsl/particle/common/bird_grid.hlsl"
    // 鱼域航点库(waterAt3等, 函数声明区) — b3引用attractWpCell
#include "hlsl/particle/physics/species/fish/f0_wp_lib.hlsl"
    // 3D噪声库 + 闪电路径点 — b3/b4噪声
#include "hlsl/particle/physics/noise_bolt.hlsl"
#include "hlsl/particle/physics/phys_state.hlsl"

[numthreads(64,1,1)]
void CSMain(uint3 DTid : SV_DispatchThreadID,
            uint3 Gid : SV_GroupID,
            uint  GI  : SV_GroupIndex){
    physState[DTid.x].alive = 0u;   // 协议头: 开头置0(pack前任何return=终止传播)
    // --- 阶段1: 死粒子孤儿回收 (live<=0早退) ---
#include "hlsl/particle/physics/body/b1_recycle.hlsl"
    // --- 阶段1b: Lua钉住粒子 — 位置冻结/bio占格/击杀脉冲/存活即return ---
#include "hlsl/particle/physics/body/b1p_lua_pin.hlsl"
    // --- 阶段1c: 摆放模式冻结粒子(#12295) — 固定位置+半径0静物:
    //     位置/姿态/尺寸实时同步+免一切物理/寿命不减/出图销毁 ---
#include "hlsl/particle/physics/body/b1q_place_pin.hlsl"
    // --- 阶段2: 类型物理参数/质量/阻力/纸片变体/雪雹坠速 ---
#include "hlsl/particle/physics/body/b2_type_params.hlsl"
    // --- 阶段2b: 泡泡/气球鼠标破裂(#2483): 精确命中即灭+直生子粒子飞溅 ---
#include "hlsl/particle/physics/body/b2b_pop.hlsl"
    // --- 阶段3: 通用力 (重力/风场/湍流/鼠标交互, 产出fishSteer*语义) ---
#include "hlsl/particle/physics/body/b3_forces.hlsl"
    // --- 阶段4: 气动阻力/升力/统一积分/陨石拖尾辉光/视图与发射器跟随 ---
#include "hlsl/particle/physics/body/b4_aero_integrate.hlsl"
    PS_PACK        // 展开写回(全字段由b1-b4自声明提供; 死亡/钉住路径已在片段内return)
}
