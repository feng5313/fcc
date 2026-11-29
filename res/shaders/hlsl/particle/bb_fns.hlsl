// ============================================================================
// bb_fns.hlsl — billboard 类型渲染函数聚合器 (#10646 类型模块化)
// 本文件不位于 type/ 目录 = 永不被激活集过滤; 其内部 type/bb_fn_*
// include 逐个过滤 (expandIncludes 嵌套处理) — 未激活类型的函数
// 定义与其 mainBody 调用片段(type/bb_call_*)同生共死, 链接安全。
// ============================================================================
    #include "type/bb_fn_firework.hlsl"
    #include "type/bb_fn_fire.hlsl"
    #include "type/bb_fn_vol.hlsl"
    #include "type/bb_fn_efield.hlsl"   // (#2919)流光·电场(分形电弧核源自原闪电bb_fn_lightning)
    #include "type/bb_fn_ripple.hlsl"
    #include "type/bb_fn_splash.hlsl"
    #include "type/bb_fn_rain.hlsl"
