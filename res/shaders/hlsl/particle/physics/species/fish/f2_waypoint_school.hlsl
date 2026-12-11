// ============================================================================
// [cs_physics·species/fish/f2_waypoint_school.hlsl] 鱼群(type6)②域索引(拆分#3343按行为域十子段): 行为优先级门/事件航点/单鱼航点决策/头鱼选举与解散/成员跟随/锚点鼠标导向/岸界让行/黄金收缩/编队槽位 — f2a~f2j顺序include(纯搬运拼接零语义变化)
// (DX11译自 glsl/particle/physics/species/fish/f2_waypoint_school.glsl)
// 管线位置: main()体
// ============================================================================
#include "hlsl/particle/physics/species/fish/f2a_gate_eventdir.hlsl"
#include "hlsl/particle/physics/species/fish/f2b_solo_wp.hlsl"
#include "hlsl/particle/physics/species/fish/f2c_anchor_elect.hlsl"
#include "hlsl/particle/physics/species/fish/f2d_member_evt_wp.hlsl"
#include "hlsl/particle/physics/species/fish/f2e_head_wp.hlsl"
#include "hlsl/particle/physics/species/fish/f2f_join_takeover.hlsl"
#include "hlsl/particle/physics/species/fish/f2g_anchor_vel.hlsl"
#include "hlsl/particle/physics/species/fish/f2h_anchor_mouse.hlsl"
#include "hlsl/particle/physics/species/fish/f2i_spacing_shore.hlsl"
#include "hlsl/particle/physics/species/fish/f2j_slot_oob.hlsl"
