#version 430 core
layout(local_size_x = 64) in;
// ============================================================================
// cs_physics.glsl — GPU粒子物理步进 CS 入口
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
// 物种类型表: t0-2叶/花瓣/蒲公英 t3纸片 t4火星(变体:萤火虫/熔滴/电弧/流星)
//   t5飞鸟 t6鱼群 t7雨 t8雪雹陨石家族(hv0-9) t9闪电 t10火 t11云雾 t12烟
//   t13烟花 t14/15水花/水波 t16昆虫; 动态类型经uBehaviorAlias重映射进内置域。
//
// ⚠ 片段在main()体内展开, 共享全部局部变量(pos/vel/accel/type/seed/p等);
//   @LUA_INJECT标记行(cs_paper_aero/cs_fish_params/cs_fish_behavior)所在
//   片段内的位置不可移动 — 注入体依赖该点局部变量作用域。
// ============================================================================
#include "glsl/particle/physics/decl_core.glsl"
    // 烟花子粒子分配器(供拖尾/爆星/星尘/陨石爆裂分配子槽)
#include "glsl/particle/physics/decl_fw_alloc.glsl"
    // 碰撞/水域mask/生物网格声明 + common库
#include "glsl/particle/physics/decl_env_water.glsl"
    // 鱼域航点库(waterAt3等, 函数声明区)
#include "glsl/particle/physics/species/fish/f0_wp_lib.glsl"
    // 3D噪声库 + 闪电路径点
#include "glsl/particle/physics/noise_bolt.glsl"

void main(){
    // --- 阶段1: 死粒子孤儿回收 (live<=0早退) ---
#include "glsl/particle/physics/body/b1_recycle.glsl"
    // --- 阶段1b: Lua钉住粒子 — 位置冻结/bio占格/击杀脉冲/存活即return ---
#include "glsl/particle/physics/body/b1p_lua_pin.glsl"
    // --- 阶段2: 类型物理参数/质量/阻力/纸片变体/雪雹坠速 ---
#include "glsl/particle/physics/body/b2_type_params.glsl"
    // --- 阶段3: 通用力 (重力/风场/湍流/鼠标交互, 产出fishSteer*语义) ---
#include "glsl/particle/physics/body/b3_forces.glsl"
    // --- 阶段4: 气动阻力/升力/统一积分/陨石拖尾辉光/视图与发射器跟随 ---
#include "glsl/particle/physics/body/b4_aero_integrate.glsl"
    // --- 物种运动块: 飞鸟(t5) ---
#include "glsl/particle/physics/species/bird.glsl"
    // --- 物种运动块: 鱼群(t6, 5段) ---
#include "glsl/particle/physics/species/fish/f1_params_scan.glsl"
#include "glsl/particle/physics/species/fish/f2_waypoint_school.glsl"
#include "glsl/particle/physics/species/fish/f3_water_forces.glsl"
#include "glsl/particle/physics/species/fish/f4_seek_integrate.glsl"
#include "glsl/particle/physics/species/fish/f5_tail_slots.glsl"
    // --- 物种运动块: 昆虫(t16) ---
#include "glsl/particle/physics/species/insect.glsl"
    // --- 阶段5: 旋转气动力矩+旋转积分 (物种排除表) ---
#include "glsl/particle/physics/body/c1_torque_rotate.glsl"
    // --- 阶段6: 寿命/清除脉冲/地面碰撞(含陨石爆裂子粒子) ---
#include "glsl/particle/physics/body/c2_life_ground.glsl"
    // --- 物种体积物理: 火焰(t10)/云雾(t11)/烟雾(t12) ---
#include "glsl/particle/physics/species/fire_smoke_cloud.glsl"
    // --- 物种: 烟花(t13, 自管物理全接管) ---
#include "glsl/particle/physics/species/fireworks.glsl"
    // --- 物种: 闪电领袖粒子(t9) ---
#include "glsl/particle/physics/species/lightning.glsl"
    // --- 阶段7: 近地减速/背景像素碰撞 ---
#include "glsl/particle/physics/body/d1_postcollide.glsl"
    // --- 阶段8: 越界回收判定 ---
#include "glsl/particle/physics/body/d2_oob_recycle.glsl"
    // --- 阶段9: 死亡路径/昆虫星尘/存活写回(epoch守卫) ---
#include "glsl/particle/physics/body/d3_death_writeback.glsl"
}
// hotreload repro marker 1990 
// hotreload repro marker 1990b
