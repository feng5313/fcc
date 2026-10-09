// ============================================================================
// [cs_physics·decl_env_water.glsl] 碰撞纹理/水域mask(最近水点场)/生物网格 声明 + common库展开
// 管线位置: 翻译单元声明区
// ============================================================================
uniform sampler2D uCollisionTex;
uniform float uHasSceneBg; // 1=背景已上传, 可供暗部亮度采样
// per-type 像素碰撞标志: 17 types packed in 5 vec4 (4 types each)
// uTypePixelCollision[type/4][type%4]: 1.0=启用像素碰撞, 0.0=禁用
uniform vec4 uTypePixelCollision[16];  // 64类型
// 水面线框mask (鱼群活动域限制; 出生rejection在cs_emit同源实现)
// — CPU bindWaterMaskUniforms每帧写入, TEXTURE7
uniform float uWaterMaskActive;   // 1=水面线框mask激活
uniform int   uWaterMaskUvLocal;  // ImageArea模式: FBO即图片矩形
uniform vec2  uWaterMaskScreen;   // (W,H) px
uniform vec2  uWaterMaskCenter;   // mask中心(屏幕px, y向下)
uniform vec2  uWaterMaskDisp;     // mask显示尺寸px
uniform vec2  uWaterMaskCosSin;   // 旋转cos/sin
uniform sampler2D uWaterMaskTex;
// 最近水点场(TEXTURE8, CPU setWaterMask像素变更时BFS预计算) —
// 每mask cell存最近水点uv(xy=任意水/zw=深水), 查询=一次texelFetch精确取水点。
// 避免径向步进漏检窄水带与步长/步数硬编码随图缩放失效,
// 水域钳制全链(域心/锚点/目标/软推)单源切换。
uniform sampler2D uWaterFieldTex; // RGBA32F res×res
uniform vec2  uWaterFieldInfo;    // (分辨率, 有水1/无水0) bindWaterMaskUniforms
// 世界屏幕尺寸(显示空间=粒子世界坐标域) — mode3出屏wrap等几何
// 语义专用; uCollision保持RT语义(巡航速度=FBO尺度校准, 勿动!)
uniform vec2  uWorldScreen;
// mask矩形中心+半宽高, **屏幕判定域坐标**(y上, 原点=RT心: ImageArea=
// 图片AABB RT局部 / FullScreen=全屏RT局部)。mask纹理域=屏幕图片域,
// 鱼位置消费点(waterMaskAt/maskRectIn/waterAt3P/oob判框/rc3探针/
// cs_emit出生域)统一先fishScrXY视投影(vs Rx(camEffAng)同源)再采样
// — Δ=0(俯视锚/特写)恒等平面pos.xy。直采平面pos.xy在视角Δ≠0时
// z泄漏屏幕y(0.2视角泄漏±0.59|z|)=视觉出框判定仍水内。
uniform vec4  uFishMaskRect;   // (cx,cy,hw,hh) 屏幕判定域, y上
// 海洋3D对齐开关 (#2100): x>0.5=海洋水体模式 — 水面=图内mask域(3D几何),
// 图外=岸(waterAt3Scr消费); CPU worker帧setOceanAlign同源上传。
// w=粒子相机距离px(cPx=2·displayH, vs_particle_mesh cameraDist同源) —
// 水面投影线/pxPerM换算消费 (#9888)。
uniform vec4  uOceanAlignA;
// #9888 水面交互物理: x=horizonV(图片v), y=fovV(rad), z=aspect, w=波高m
uniform vec4  uOceanAlignB;
// #9888 粒子域px→图片UV仿射: iuv = pos.xy·C.xy + C.zw (与VS同源)
uniform vec4  uOceanAlignC;
// #9964 浮叶随波漂移: x,y=云风向单位向量(世界xz, 与FFT波传播/体积云
// 漂移同源; 静风=(0,0)), z=峰波相速m/s(√(gλ/2π)·waveSpeed倍率), w=0
uniform vec4  uOceanAlignD;
// 视角滑条全局回退值(c2海洋块视投影; 无归属粒子, sortProgram/VS同款)
uniform float uViewAngle;
// #9888 GL水波sim高度场(TEXTURE9, R=height; 域=全FBO[0,1]² v向上)
uniform sampler2D uRippleHFPhy;
uniform float uRippleHFOn;
// #9888 水面事件队列 (binding=16): 粒子触水→(iuv.xy, radiusPx, strength)
// CPU帧首清零count, 物理CS原子append, render()回读→主线程injectDropAt
layout(std430, binding = 16) coherent buffer WaterEvents {
    uint weCount; uint wePad[3]; vec4 weEv[64];
};
void waterEvent(vec2 iuv, float radiusPx, float strength) {
    uint ei = atomicAdd(weCount, 1u);
    if (ei < 64u) weEv[ei] = vec4(iuv, radiusPx, strength);
}
// 粒子(RT居中px+y上, z深度px) → 3D水面(y=0平面)在当前深度的屏幕投影线。
// 对齐链与天空/海洋同源: pitch=(horizonV-iuv.y)·fovV, d_m=k·(cPx-z),
// 水面 pitch_c=asin(-camH/d_m) → yPx=(0.5-v_c)·H_rt。
// 返回(yPx, pitchC, dM): yPx=水线RT居中y上; pitchC=该处射线俯仰(rad<0);
// dM=相机到水面点距离m(浮体bob幅度px/m换算用)。
vec3 oceanSurfPx(vec2 posXY, float zPx) {
    float cPx  = max(uOceanAlignA.w, 1.0);
    float viewZ = max(cPx - zPx, cPx * 0.08);
    float dM   = max(uOceanAlignA.z * viewZ, 1e-3);
    float s    = clamp(-uOceanAlignA.y / dM, -0.9995, 0.9995);
    float pc   = asin(s);
    float vC   = uOceanAlignB.x - pc / max(uOceanAlignB.y, 1e-4);
    return vec3((0.5 - vC) * uCollision2.x, pc, dM);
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
// 水波透视T(0~1, 全局) — 生产权威链: Ripple emitter vfxE →
// main_dx11 rp.perspective → dx11ripples → getWindParams → setRippleWindParams
// → ripplePersp_(与mesh VS鱼折射/透视渲染uRippleB.x同源); CPU随
// bindWaterMaskUniforms每帧上传(rAct门控: 水波未激活=0)。消费: 鱼块
// mode3/fsv9/mode4游速图顶×(1-T)。
uniform float uFishPerspT;
// 水域纵向范围(mask局部v域[top,bot], 全图水域=[0,1]) — 游速透视
// 衰减参考域(与mesh VS上小下大同一来源bindWaterMaskUniforms上传)
uniform vec2  uFishPerspSpan;
// 水面mask采样公共库: maskLocal19/waterMaskAt (与cs_emit同源统一;
// 依赖的uniform已在上方声明: uWaterMaskActive/uWaterMaskCosSin/uFishMaskRect/uWaterMaskTex)
#include "glsl/common/water_mask.glsl"

// 生物粒子空间管理系统 — nx×ny×nz格×4槽位网格(binding=15, 鱼行为域6专用):
// 满格移动约束 + 槽位增量迁移(claim-then-release) + 邻域行为力数据源(分离/
// 群游/捕食躲避)。uBioGrid.x=0时全部路径旁路(零回归); 域=env bounds轴向均分。
uniform vec4 uBioGrid;     // x=enable(1=开) y=predation(1=开) z=悬殊体长倍率(默认2.0) w=eatScale捕食半径系数(默认0.35)
uniform vec3 uBioGridMin;  // 网格域下界(鱼域收紧后值, =出生/目标/网格同源)
uniform vec3 uBioGridMax;  // 网格域上界(鱼域收紧后值)
uniform vec3 uBioDim;      // 每轴格数(nx,ny,nz) #9361: xy按图/屏长宽比, z=min(x,y)
#include "glsl/common/bio_grid.glsl"
