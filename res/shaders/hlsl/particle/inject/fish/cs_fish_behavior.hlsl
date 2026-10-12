// ============================================================================
// cs_fish_behavior.hlsl — @LUA_INJECT:cs_fish_behavior 注入体片段 (HLSL)
// 本文件非独立编译单元: 由 extensions/fish/fish.lua 读取本文件 + bake
// 占位符后经 shader.set_inject(hook=cs_fish_behavior, id=fish) 整行替换
// 宿主 res/shaders/hlsl/particle/cs_physics.hlsl (physics/species/fish/
// f5_tail_slots.hlsl 展开) 中的标记行 `// @LUA_INJECT:cs_fish_behavior`
// (对应GLSL版 inject/fish/cs_fish_behavior.glsl)。
// 作用域(宿主main局部): aliasP(bool)/shapeParam/size + SCALE_B(lua前导
// 声明的static const float数组)。
// 占位符: __NVM1__=变体数-1 — fish.lua bake() 替换。
// 语法验证: temp/hlslC_inj_fish_cs.hlsl harness (fxc cs_5_0 0错误)。
// ============================================================================
// === #1822 lua注入: 鱼缸 cs_fish_behavior — 生态行为体(EMA后) — CS每帧GPU执行 ===
// (#2020 模板外置: 源出 extensions/fish/fish.lua CS_BEHAVIOR_BODY, fish.lua
//  读取本文件 + bake 占位符后经 shader.set_inject(hook=cs_fish_behavior,
//  id=fish) 提交)
// 扫描守卫: q.typeColor.x == __TT__u(粒子存储的原始动态type id —
//   仅本鱼缸类型参与生态互作; 内置type6鱼与本类型互不干扰)。
// 自身守卫: aliasP — 内置type6鱼群不走鱼缸角色行为力/boids/yaw钉屏
//   (tankRole[shapeParam 0..9]=鱼缸前10物种角色, 无守卫即误中)。
// qv反推: own-domain连续槽段 ⇒ 变体号 = 槽 - __TB__, 直接有效。
// 占位符: __NVM1__=变体数-1 — fish.lua bake() 替换
if(aliasP){
    int spB = clamp((int)(shapeParam + 0.5), 0, __NVM1__);
    // ④size还原(与params点size*=SCALE_P配对, 防逐帧累乘)
    size /= SCALE_B[spB];


}
