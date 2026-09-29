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
// mask矩形中心+半宽高, **鱼模拟域坐标**(y上, 原点=鱼域中心: ImageArea=
// 图片AABB RT局部原点图心 / FullScreen=全屏RT局部原点屏心)。
// 鱼域坐标与世界屏域仅在"图居中+RT==AABB"时重合; 缩放后图心偏离屏心
// (光标锚点缩放)+RT封顶(2x屏像素)/量化(256x64块+缩半滞回)使RT≠AABB —
// 把鱼域当世界屏域换算会放大=采样误判水内=游出mask; 缩小=活动范围塌缩。
// 所有mask消费点(waterMaskAt/maskRectIn/waterAt3/
// oob判框/rc3探针/cs_emit出生域)统一走maskLocal19()单公式, C++按scope把
// 矩形换算成鱼域坐标一次到位。
uniform vec4  uFishMaskRect;   // (cx,cy,hw,hh) 鱼域坐标, y上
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
