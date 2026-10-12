// ============================================================================
// [cs_physics·decl_env_water.hlsl] 碰撞纹理/水域mask(最近水点场)/生物网格 声明 + common库展开
// (DX11译自 glsl/particle/physics/decl_env_water.glsl; 松散uniform已并入decl_core.hlsl的b1,
//  此处仅纹理/采样器资源声明+函数; 纹理寄存器按规范2A: t36 collision, t39 waterMask,
//  t41 waterField, t37 rippleHFPhy)
// 管线位置: 翻译单元声明区
// ============================================================================
Texture2D uCollisionTex : register(t36);   // GL TEXTURE4像素碰撞(规范2A: t(32+4))
SamplerState s0 : register(s0);   // linear + clamp (waterMask等采样)
SamplerState s1 : register(s1);   // point + clamp
// 水面线框mask (鱼群活动域限制; 出生rejection在cs_emit同源实现)
// — CPU bindWaterMaskUniforms每帧写入 (GL TEXTURE7 → t39)
Texture2D uWaterMaskTex : register(t39);
// 最近水点场(GL TEXTURE8, CPU setWaterMask像素变更时BFS预计算) —
// 每mask cell存最近水点uv(xy=任意水/zw=深水), 查询=一次texelFetch(Load)精确取水点。
// 避免径向步进漏检窄水带与步长/步数硬编码随图缩放失效,
// 水域钳制全链(域心/锚点/目标/软推)单源切换。
Texture2D uWaterFieldTex : register(t41);  // RGBA32F res×res (规范2A: t41)
// #9888 GL水波sim高度场(GL TEXTURE9; R=height; 域=全FBO[0,1]² v向上) → t37
Texture2D uRippleHFPhy : register(t37);
// #9888 水面事件队列 (GL binding=16 → UAV表u6): 粒子触水→(iuv.xy, radiusPx, strength)
// CPU帧首清零count, 物理CS原子append, render()回读→主线程injectDropAt
struct WaterEventsBuf {
    uint weCount; uint wePad[3]; float4 weEv[64];
};
RWStructuredBuffer<WaterEventsBuf> waterEvents : register(u6);
void waterEvent(float2 iuv, float radiusPx, float strength) {
    uint ei;   // GL: atomicAdd(weCount, 1u)
    InterlockedAdd(waterEvents[0].weCount, 1u, ei);
    if (ei < 64u) waterEvents[0].weEv[ei] = float4(iuv, radiusPx, strength);
}
// 粒子(RT居中px+y上, z深度px) → 3D水面(y=0平面)在当前深度的屏幕投影线。
// 对齐链与天空/海洋同源: pitch=(horizonV-iuv.y)·fovV, d_m=k·(cPx-z),
// 水面 pitch_c=asin(-camH/d_m) → yPx=(0.5-v_c)·H_rt。
// 返回(yPx, pitchC, dM): yPx=水线RT居中y上; pitchC=该处射线俯仰(rad<0);
// dM=相机到水面点距离m(浮体bob幅度px/m换算用)。
float3 oceanSurfPx(float2 posXY, float zPx) {
    float cPx  = max(uOceanAlignA.w, 1.0);
    float viewZ = max(cPx - zPx, cPx * 0.08);
    float dM   = max(uOceanAlignA.z * viewZ, 1e-3);
    float s    = clamp(-uOceanAlignA.y / dM, -0.9995, 0.9995);
    float pc   = asin(s);
    float vC   = uOceanAlignB.x - pc / max(uOceanAlignB.y, 1e-4);
    return float3((0.5 - vC) * uCollision2.x, pc, dM);
}
// 水上运动域最小离水高度m (#9888 风主令: 空中实体永远在3D水面以上;
// 与 vs oceanTypeHeight 同值)
float oceanMinHtM(uint t) {
    if (t == 5u)  return 6.0;    // 飞鸟
    if (t == 16u) return 1.5;    // 昆虫
    if (t == 10u) return 2.0;    // 火焰
    if (t == 11u) return 6.0;    // 云雾
    if (t == 12u) return 5.0;    // 烟雾
    return 0.0;
}
// 水面mask采样公共库: maskLocal19/waterMaskAt (与cs_emit同源统一;
// 依赖的uniform已并入b1(decl_core.hlsl): uWaterMaskActive/uWaterMaskCosSin/uFishMaskRect;
// 纹理uWaterMaskTex(t39)/uWaterFieldTex(t41)/采样器s0已在上方声明)
#include "hlsl/common/water_mask.hlsl"

// 生物粒子空间管理系统 — nx×ny×nz格×4槽位网格(GL binding=15→u7, 鱼行为域6专用):
// 满格移动约束 + 槽位增量迁移(claim-then-release) + 邻域行为力数据源(分离/
// 群游/捕食躲避)。uBioGrid.x=0时全部路径旁路(零回归); 域=env bounds轴向均分。
// (uBioGrid/uBioGridMin/uBioGridMax/uBioDim已并入b1(decl_core.hlsl))
#include "hlsl/common/bio_grid.hlsl"
