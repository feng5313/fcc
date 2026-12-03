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
// #10284 波面信息图(dx11ocean surfaceInfoSrv; RGBA16F 图片UV域) → t40:
//   R=叠加波面高度m(grid面+FFT主/细节+交互波, 岸坡截断) G,B=浮力方向(法线)
//   xz A=水流速度m/s(A<0=非水面无效)。流向单位向量=全局水流方向
//   (uOceanAlignD.w>0.5 模式: D.xy)。浮叶贴波面起伏/随流漂移消费。
Texture2D uOceanSurfTex : register(t40);
// #2990 变体浮力船体包围盒 (t23; float4[type*256+variant]=(rx,yMin,yMax,rz)
// 局部单位域, setMeshData按变体区间展平计算) — 块体浮力按真实几何吃水/排水。
StructuredBuffer<float4> uHullParams : register(t23);
float4 hullOf(uint ty, uint vv) { return uHullParams[ty * 256u + vv]; }
float4 oceanSurfAt(float2 iuv) {
    return uOceanSurfTex.SampleLevel(s0, saturate(iuv), 0.0);
}
// #9888 水面事件队列 (GL binding=16 → UAV表u6): 粒子触水→(iuv.xy, radiusPx, strength, kind)
// CPU帧首清零count, 物理CS原子append, render()回读→主线程injectDropAt
// #2530 kind: 1=叶族轻物(落叶/花瓣/蒲公英/纸片, 仅轻微涟漪) 2=浮力物体 3=陨石
// #2990 kind 4=浮体水线沫源 (CPU→FFT沫场注入, 非涟漪高度场)
struct WaterEventsBuf {
    uint weCount; uint wePad[3]; float4 weEv[64]; float weKind[64];
};
RWStructuredBuffer<WaterEventsBuf> waterEvents : register(u6);
void waterEvent(float2 iuv, float radiusPx, float strength, float kind) {
    uint ei;   // GL: atomicAdd(weCount, 1u)
    InterlockedAdd(waterEvents[0].weCount, 1u, ei);
    if (ei < 64u) {
        waterEvents[0].weEv[ei] = float4(iuv, radiusPx, strength);
        waterEvents[0].weKind[ei] = kind;
    }
}
// 粒子(RT居中px+y上, z深度px) → 3D水面(y=0平面)在当前深度的屏幕投影线。
// 对齐链与天空/海洋同源: pitch=(horizonV-iuv.y)·fovV, d_m=k·(cPx-z),
// 水面 pitch_c=asin(-camH/d_m) → yPx=(0.5-v_c)·H_rt。
// #10287 水流模式(D.w≥0.5)且海洋地平线有效: 锚=uOceanHorizon (与渲染水面
// 同源, 天际线≠水面顶缘时叶贴错水线=远场浮空根因); 否则保持 B.x 天际线。
// 返回(yPx, pitchC, dM): yPx=水线RT居中y上; pitchC=该处射线俯仰(rad<0);
// dM=相机到水面点距离m(浮体bob幅度px/m换算用)。
float3 oceanSurfPx(float2 posXY, float zPx) {
    float cPx  = max(uOceanAlignA.w, 1.0);
    float viewZ = max(cPx - zPx, cPx * 0.08);
    float dM   = max(uOceanAlignA.z * viewZ, 1e-3);
    float s    = clamp(-uOceanAlignA.y / dM, -0.9995, 0.9995);
    float pc   = asin(s);
    float anch = (uOceanAlignD.w > 0.5 && uOceanHorizon >= 0.0)
               ? uOceanHorizon : uOceanAlignB.x;
    float vC   = anch - pc / max(uOceanAlignB.y, 1e-4);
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
// #2412 真实浮力物理库 (波面状态/波面垂直速度/薄片垂荡/块体排水;
// 消费方=c2_life_ground 叶族漂浮与3D物体浮沉)
#include "hlsl/common/buoyancy.hlsl"
