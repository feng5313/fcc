// ============================================================================
// cs_physics.hlsl — GPU粒子物理步进 CS 入口 (DX11译自 glsl/particle/cs_physics.glsl)
//
// 结构: 本文件=管线骨架; 实现按"声明区/管线阶段/物种"拆分至 physics/ 子目录
// (shader_manager加载时文本展开include; 预处理token流与拆分前完全一致 —
//  仅新增注释与#line行号指令, 编译结果位相同, 已机械验证)。
// main() 管线(按include顺序):
//   b1 死粒子回收 → b2 类型参数/质量/阻力 → b3 通用力(风/湍流/鼠标)
//   → b4 气动/统一积分/陨石拖尾 → [物种运动块] 鸟→鱼(5段)→昆虫
//   → c1 旋转扭矩 → c2 寿命/地面碰撞 → [体积物理] 火/烟/云 → 烟花 → 闪电
//   → d1 像素碰撞 → d2 越界回收 → d3 死亡/星尘/写回
//
// 物种类型表: t0-2叶/花瓣/蒲公英 t3纸片 t4流光(变体:萤火虫/熔滴/电弧/流星)
//   t5飞鸟 t6鱼群 t7雨 t8雪雹陨石家族(hv0-9) t9闪电 t10火 t11云雾 t12烟
//   t13烟花 t14/15水花/水波 t16昆虫; 动态类型经uBehaviorAlias重映射进内置域。
//
// ⚠ 片段在main()体内展开, 共享全部局部变量(pos/vel/accel/type/seed/p等);
//   @LUA_INJECT标记行(cs_fish_params/cs_fish_behavior)所在
//   片段内的位置不可移动 — 注入体依赖该点局部变量作用域。
//
// ----------------------------------------------------------------------------
// DX11资源绑定 (规范§2寄存器表):
//   UAV: u0 particles | u1 freeList(freeIndices) | u2 counters | u3 emitters
//        | u4 slotEpochs | u5 varParams | u6 waterEvents | u7 bioGrid(bioBuf)
//   SRV(纹理): t36 uCollisionTex | t37 uRippleHFPhy | t39 uWaterMaskTex
//        | t41 uWaterFieldTex
//   采样器: s0 linear+clamp | s1 point+clamp
//   cbuffer: b0 Env(原std140 UBO逐字节一致) | b1 PhysicsParams(原GLSL松散
//        uniform并入, 等价C++ struct见decl_core.hlsl头部注释)
// ============================================================================
#include "hlsl/particle/physics/decl_core.hlsl"
    // 烟花子粒子分配器(供拖尾/爆星/星尘/陨石爆裂分配子槽)
#include "hlsl/particle/physics/decl_fw_alloc.hlsl"
    // 碰撞/水域mask/生物网格声明 + common库
#include "hlsl/particle/physics/decl_env_water.hlsl"
    // 鸟群专用空间哈希网格(#2327 v10, 复用bioBuf尾区)
    // (#2349) FCC_NO_BIRD/FISH_PHYSICS: species物理编译期裁剪 — 未激活
    // 物种的物理段#if跳过(fxc对CSMain巨函数超线性, 666KB全量冷编107s,
    // 裁fish+bird体内段后6.1s); 宏由C++按发射器激活集∪registry动态注册
    // 推导, 参与磁盘缓存hash(各激活态独立寻址)。
    // 注意: 只裁 CSMain 体内段(bird/f1-f5)与bird_grid专属库 — f0_wp_lib
    // 是公共依赖(waterAt3被insect/d2/bio_grid引用, attractWpCell被b3
    // 引用), 不可裁。
#include "hlsl/particle/common/bird_grid.hlsl"
    // 鱼域航点库(waterAt3等, 函数声明区) — 公共依赖, 常驻
#include "hlsl/particle/physics/species/fish/f0_wp_lib.hlsl"
    // 3D噪声库 + 闪电路径点
#include "hlsl/particle/physics/noise_bolt.hlsl"

[numthreads(64,1,1)]
void CSMain(uint3 DTid : SV_DispatchThreadID,
            uint3 Gid : SV_GroupID,
            uint  GI  : SV_GroupIndex){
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
    // --- 物种运动块: 飞鸟(t5) ---
#ifndef FCC_NO_BIRD_PHYSICS
#include "hlsl/particle/physics/species/bird.hlsl"
#endif
    // --- 物种运动块: 鱼群(t6, 5段) ---
#ifndef FCC_NO_FISH_PHYSICS
#include "hlsl/particle/physics/species/fish/f1_params_scan.hlsl"
#include "hlsl/particle/physics/species/fish/f2_waypoint_school.hlsl"
#include "hlsl/particle/physics/species/fish/f3_water_forces.hlsl"
#include "hlsl/particle/physics/species/fish/f4_seek_integrate.hlsl"
#include "hlsl/particle/physics/species/fish/f5_tail_slots.hlsl"
#endif
    // --- 物种运动块: 昆虫(t16) ---
#include "hlsl/particle/physics/species/insect.hlsl"
    // --- 阶段5: 旋转气动力矩+旋转积分 (物种排除表) ---
#include "hlsl/particle/physics/body/c1_torque_rotate.hlsl"
    // --- 阶段6: 寿命/清除脉冲/地面碰撞(含陨石爆裂子粒子) ---
#include "hlsl/particle/physics/body/c2_life_ground.hlsl"
    // --- 物种体积物理: 火焰(t10)/云雾(t11)/烟雾(t12) ---
#include "hlsl/particle/physics/species/fire_smoke_cloud.hlsl"
    // --- 物种: 烟花(t13, 自管物理全接管) ---
#include "hlsl/particle/physics/species/fireworks.hlsl"
    // --- 物种: 闪电领袖粒子(t9) ---
#include "hlsl/particle/physics/species/lightning.hlsl"
    // --- 阶段7: 近地减速/背景像素碰撞 ---
#include "hlsl/particle/physics/body/d1_postcollide.hlsl"
    // --- 阶段8: 越界回收判定 ---
#include "hlsl/particle/physics/body/d2_oob_recycle.hlsl"
    // --- 阶段9: 死亡路径/昆虫星尘/存活写回(epoch守卫) ---
#include "hlsl/particle/physics/body/d3_death_writeback.hlsl"
}
// hotreload repro marker 1991 
// hotreload repro marker 1991b
