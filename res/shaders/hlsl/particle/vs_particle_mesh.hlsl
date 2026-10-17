// ============================================================================
// hlsl/particle/vs_particle_mesh.hlsl — mesh pass 顶点着色器
// (DX11 移植自 glsl/particle/vs_particle_mesh.glsl, 逐段忠实转换)
// ============================================================================
// 绑定 (规范表2A/2C/2D):
//   t0  StructuredBuffer<Pool128>  particleData (粒子池, 每粒子32f=128B; GL不写readonly
//        是为VS注入可写per-particle数据 — DX11 VS只有SRV, 现行注入不写, 语义不变)
//   t6  StructuredBuffer<uint>  meshIdx      — compact 后的活粒子索引 (GL binding6)
//   t4  StructuredBuffer<float4> meshVerts   — 顶点流(2×float4/顶点) (GL binding4)
//   t5  StructuredBuffer<int4>  meshInfo     — [64]每类型mesh元数据 (GL binding5)
//   t11 StructuredBuffer<int>   meshVarOff   — 非均匀变体偏移表 (GL binding11)
//   t13 StructuredBuffer<float4> varParams   — 动态变体参数 (GL binding13)
//   t3  StructuredBuffer<EmitterGPU> emitters
//   t37 Texture2D uRippleHF — GL水波sim纹理 RG32F (采样 s0 linear+clamp)
//   b1  cbuffer ParticleMeshVS — 松散 uniform 并入 (见下方 C++ struct)
// GPU-driven: 无输入装配, SV_VertexID/SV_InstanceID 直读
// 矩阵: GLSL mat3 列主序 M*v → HLSL 转置构造 float3x3 + mul(v,M), 处处注释
// ----------------------------------------------------------------------------
// b1 等价 C++ struct (particle_dx11_bindings.h 收录, 布局逐字段一致):
//   struct alignas(16) ParticleMeshVSParams {
//       float uTypeVfx[64][4];                          // reg    0..1023
//       float uTypeLight[64][4];                        // reg 1024..2047
//       float uTypeAniso[64][4];                        // reg 2048..3071
//       float uTypeNormalWind[64][4];                   // reg 3072..4095
//       float uOceanAlignA[4];                          // reg 4096
//       float uOceanAlignB[4];                          // reg 4097
//       float uOceanAlignC[4];                          // reg 4098
//       float uRippleB[4];                              // reg 4099 [水波透视vfxE, perturbance, 0, 0]
//       float uRippleC[4];                              // reg 4100 [windDirX, windDirY, windAmp, 0]
//       float uRippleD[4];                              // reg 4101 [turbAmp, windPhase, turbPhase, gustAmp]
//       float uRippleE[4];                              // reg 4102 [0, 0, active, 0]
//       float uFishMaskRect[4];                         // reg 4103 [cx, cy, hw, hh]
//       float uScreenSize[2]; float uWorldScreen[2];    // reg 4104
//       float uEnvWindExt[2]; float uWaterMaskCosSin[2];// reg 4105
//       float uFishPerspSpan[2]; float uTime; float uViewAngle;   // reg 4106
//       float uInsectDisplayMode; float uFishCamBack;
//       int uCurrentType; int uHaloPass;                // reg 4107
//       int uHailPassMode; int uEmitterWindCount;
//       int uDynTexBase; int _p0;                       // reg 4108
//       float uTypeWindFactorArr[16][4];                // reg 4109..4124 (64 float 按4/reg)
//       int   uTexBaseArr[16][4];                       // reg 4125..4140 (64 int 按4/reg)
//       uint  uBehaviorAliasArr[16][4];                 // reg 4141..4156 (64 uint 按4/reg)
//       int   uTypeDepthModeArr[16][4];                 // reg 4157..4172 (64 int 按4/reg)
//       int   uTypeVariantCountArr[16][4];              // reg 4173..4188 (64 int 按4/reg)
//   };
// ============================================================================
// 池t0=结构化SRV(stride128; D3D11禁structured+RAW双misc标志→无RAW字节视图)。
// Pool128与CS Particle(decl_core: 8×float4)同布局; 死代码消除后仅取所需float4分量。
struct Pool128 { float4 f[8]; };
StructuredBuffer<Pool128> particleData : register(t0);
// float流访问器: 全局float下标i → 粒子(i>>5)第((i>>2)&7)个float4的(i&3)分量
float pdF(int i) { return particleData.Load(i >> 5).f[(i >> 2) & 7][i & 3]; }
StructuredBuffer<uint>   meshIdx      : register(t6);
StructuredBuffer<float4> meshVerts    : register(t4);
StructuredBuffer<int4>   meshInfo     : register(t5);
StructuredBuffer<int>    meshVarOff   : register(t11);
StructuredBuffer<float4> varParams    : register(t13);
Texture2D                uRippleHF    : register(t37);
SamplerState             s0           : register(s0);   // linear + clamp

// GLSL mod(a,b) → (a - b*floor(a/b)) (fmod 截断语义负数不同, 必须用左式 — 规范§4)
float glMod(float a, float b){ return a - b * floor(a / b); }

cbuffer ParticleMeshVS : register(b1) {
    float4 uTypeVfx[64];         // 雪花等: 蓬松/闪光/翻滚 → 尺寸与外观 (昆虫type16已改per-emitter, 见下)
    float4 uTypeLight[64];       // [lightDirRoll, lightDirPitch, lightDirStr, envAmbientCoef]
    float4 uTypeAniso[64];
    float4 uTypeNormalWind[64];
    float4 uOceanAlignA;         // x=enable, y=camH(m), z=k(m/px), w=保留
    float4 uOceanAlignB;         // x=horizonV, y=fovV(rad), z=aspect, w=waveHeight(m)
    float4 uOceanAlignC;         // 粒子域中心px→图片UV仿射: iuv = pos.xy·C.xy + C.zw
    float4 uRippleB;             // [水波透视vfxE, perturbance, 0, 0] (dx11ripples同源)
    float4 uRippleC;             // [windDirX, windDirY, windAmp, 0] (风生微波同源)
    float4 uRippleD;             // [turbAmp, windPhase, turbPhase, gustAmp]
    float4 uRippleE;             // [0, 0, active, 0]
    float4 uFishMaskRect;        // mask矩形鱼域坐标(cx,cy,hw,hh) — 鱼透视v坐标换算(同cs_physics)
    float2 uScreenSize;
    float2 uWorldScreen;         // 世界域尺寸(粒子pos坐标域) — 透视cameraDist/focalLen用此, 非RT
    float2 uEnvWindExt;          // 全局外部风叠加 (X右 Y上, 世界坐标)
    float2 uWaterMaskCosSin;     // 图旋转cos/sin(同cs_physics maskLocal19)
    float2 uFishPerspSpan;       // 水域纵向范围(mask局部v域[top,bot], 全图水域=[0,1]) — 透视参考域
    float  uTime;
    float  uViewAngle;           // 0=俯视 … 0.5=平视 … 1=仰视
    float  uInsectDisplayMode;   // 1=单粒子展示模式(头向上翅膀展平居中), 0=正式飞行(无影响)
    float  uFishCamBack;         // #2073: 鱼域取景相机后移量(=鱼域z上界; 0=无)
    int    uCurrentType;
    int    uHaloPass;            // 1=光晕溢出pass(mesh放大1.6x), 0=正常翅膀渲染
    int    uHailPassMode;        // 雪雹pass二分 (1=flake quad only无深度 / 2=mesh变体only写深度)
    int    uEmitterWindCount;    // 可用emitter条目数 (越界回退per-type表)
    int    uDynTexBase;          // 动态域槽位起点(CPU单源TEX_DYN_BASE; shader零槽位硬编码)
    int    _p0;
    float4 uTypeWindFactorArr[16];      // uTypeWindFactor[64]: per-type 风感度(回退: emitter无override时)
    int4   uTexBaseArr[16];             // uTexBase[64]: 每类型贴图基址(variantIdx = texIdx - base; -1=无变体域)
    uint4  uBehaviorAliasArr[16];       // uBehaviorAlias[64]: 行为域别名表(动态注册类型映射, 默认=identity)
    int4   uTypeDepthModeArr[16];       // uTypeDepthMode[64]: 类型mesh深度模式(registry set_mesh_depth_mode)
    int4   uTypeVariantCountArr[16];    // uTypeVariantCount[64]: 类型变体域总数(own-domain判定用; 与cs_emit同源)
};
// GLSL uniform 数组按 4/reg 打包(规范2C) — 同名访问函数保持语义
int   uTexBase(int i)        { return uTexBaseArr[(i) >> 2][(i) & 3]; }
uint  uBehaviorAlias(uint i) { return uBehaviorAliasArr[(i) >> 2][(i) & 3]; }
int   uTypeDepthMode(uint i) { return uTypeDepthModeArr[(i) >> 2][(i) & 3]; }
int   uTypeVariantCount(int i){ return uTypeVariantCountArr[(i) >> 2][(i) & 3]; }
float uTypeWindFactor(uint i){ return uTypeWindFactorArr[(i) >> 2][(i) & 3]; }

// 昆虫per-emitter参数: 粒子 extra.y=发射器索引 → 该发射器的vfx/光照/各向异性/法线
// (多昆虫发射器不再互相覆盖参数; 非昆虫类型仍用上面的per-type表)
// ⚠ 布局与 uploadEmitterData EmitterGPUData 严格一致 (14×vec4=224B)
struct EmitterGPU { float4 posShape, sizeDir, velParams, typeParams, lifeParams, emitParams, extraParams, dirCone, windEnv, lightParams, anisoParams, normalWind, emitShift, viewParams; };
StructuredBuffer<EmitterGPU> emitters : register(t3);

// ── 鱼群水波折射 (mode4固定位置): GL自有水波sim直采 (零CPU回读) ──
// ── 海洋3D对齐 (#9888): 粒子3D位置 vs 海洋水面高度 → 水下权重 ──
// 对齐: P=(0,camH,0)+rd·(viewZ·k), rd 与 sky/ocean skImageUVToRay 同式;
// k(m/px)=CPU动态标定(水域mask中心 z=0 粒子沉水下1m)。vUnder=1水下 →
// FS写折射层(t5); 波高作软过渡带 (粒子贴水面半浸没)。
// 类型高度域 (对齐海洋世界y坐标, 米): 按粒子特性约束其3D运动空间 —
// 鱼行为域(内置+动态鱼缸)恒在水下层, 空中实体恒在水上层, 水面实体贴波面。
// 折射判定读此3D高度位置 vs 波面(y=0), 类型不进折射通路 (#9888)。
float oceanTypeHeight(uint type, uint beh) {
    if (beh == 6u) return -1.2;                                // 鱼行为域: 水下1.2m
    if (type == 6u) return -1.2;                               // 内置鱼群
    if (type == 5u) return 6.0;                                // 飞鸟
    if (type == 0u || type == 1u || type == 2u) return 2.5;    // 叶/瓣/蒲公英
    if (type == 3u) return 2.5;                                // 纸片
    if (type == 16u) return 1.5;                               // 昆虫
    if (type == 8u) return 3.0;                                // 雪雹
    if (type == 4u) return 3.0;                                // 火星
    if (type == 9u) return 8.0;                                // 闪电
    if (type == 10u) return 2.0;                               // 火焰
    if (type == 13u) return 10.0;                              // 烟花
    if (type == 12u) return 5.0;                               // 烟雾
    if (type == 11u) return 6.0;                               // 云汽
    if (type == 14u) return 30.0;                              // 体积云雾: 高空
    if (type == 15u) return 0.8;                               // 水花/涟漪环: 贴波面上方
    return 2.0;                                                 // 其余(雨等billboard): 低空
}

// 风生微波公共库: rippleHash/Noise/Fbm/DPhase + windRippleVec
// (与fs_particle_mesh统一; vs消费=windSwellOffset低通涌浪版;
//  全频windRippleOffset由FS per-pixel版本承担)
#include "hlsl/common/wind_ripple.hlsl"
float3 windSwellOffset(float2 iuv, float3 w /*dirX,dirY,amp*/, float4 tw /*turbAmp,windPhase,turbPhase,gustAmp*/){
    // 风浪涌浪VS专用版 (ps_render.hlsl windRippleOffset低通移植):
    // 只保留主波列w1+偏转列w1b (k1×1.15) — k2细波(×2.2)/w5鱼鳞纹(×3.6/4.7)
    // 波长<鱼mesh三角尺寸(30-60px), per-vertex采样必混叠 → 由FS
    // per-pixel全频版本承担; k1>80(微风毛细波,波长<屏宽/80)整体门控→0
    if(w.z <= 1e-5) return float3(0.0,0.0,0.0);
    float ampN = clamp(w.z / 0.9, 0.0, 1.0);
    float k1 = lerp(110.0, 28.0, ampN);
    float swellGate = 1.0 - smoothstep(40.0, 80.0, k1);   // 毛细波不进VS
    if(swellGate <= 0.001) return float3(0.0,0.0,0.0);
    float turbAmp = tw.x, windPhase = tw.y, turbPhase = tw.z, gustAmp = tw.w;
    float2 tUv = iuv * 2.6 + w.xy * windPhase * 0.35;
    float turb = rippleFbm(tUv + float2(0.0, turbPhase * 0.18));
    float mod1 = 1.0 - turbAmp * 0.55 + turbAmp * 1.3 * turb;
    mod1 = max(mod1, 0.15);
    float amp = w.z * mod1 * (1.0 + gustAmp * 0.5);
    float spd1 = lerp(2.0, 6.5, ampN);
    float2 wq = iuv * 3.5;
    float2 warp = float2(rippleFbm(wq + float2(0.0, turbPhase * 0.11)),
                     rippleFbm(wq + float2(5.2, 1.7 + turbPhase * 0.13))) - 0.44;
    float2 wuv = iuv + warp * (0.8 / k1);
    const float ca = 0.9515, sa = 0.3048;           // cos/sin(17.5°) 偏转列
    float2 dirB = float2(w.xy.x * ca - w.xy.y * sa, w.xy.x * sa + w.xy.y * ca);
    float w1  = sin(rippleDPhase(k1, w.xy, wuv, windPhase, spd1));
    float w1b = sin(rippleDPhase(k1 * 1.15, dirB, wuv, windPhase, spd1 * 0.85) + 1.7);
    float slope = (0.62 * w1 + 0.38 * w1b) * 0.62 * amp * swellGate;
    return float3(w.xy * slope, slope);   // xy=折射偏移(与背景同量纲), z=波峰标量(焦散)
}
float3 hsl2rgb(float h,float l,float s){
float C=(1.0-abs(2.0*l-1.0))*s,X=C*(1.0-abs(glMod(h*6.0,2.0)-1.0)),M=l-C*0.5;
float3 rgb;
if(h<1.0/6.0)rgb=float3(C,X,0);else if(h<2.0/6.0)rgb=float3(X,C,0);
else if(h<3.0/6.0)rgb=float3(0,C,X);else if(h<4.0/6.0)rgb=float3(0,X,C);
else if(h<5.0/6.0)rgb=float3(X,0,C);else rgb=float3(C,0,X);
return rgb+M;
}
float3 meshClassicRGB(uint type){
if(type==6u)return float3(0.96,0.97,0.98);
if(type==7u)return float3(0.90,0.92,0.94);
if(type==8u)return float3(0.93,0.94,0.95);
if(type==9u)return float3(0.98,0.96,0.88);
if(type==10u)return float3(1.0,0.45,0.08);
if(type==11u)return float3(1.0,1.0,1.0);
if(type==12u)return float3(0.25,0.24,0.22);
if(type==14u)return float3(0.22,0.42,0.58);
 if(type==15u)return float3(0.18,0.38,0.54);
  if(type==5u)return float3(0.72,0.54,0.36); // 飞鸟暖棕 (随机模型由贴图主导)
  if(type==16u)return float3(0.40,0.60,0.95); // 昆虫默认蓝 (随机模型时由贴图主导)
  if(type==6u)return float3(0.85,0.88,0.90); // 鱼群银灰兜底 (FS主导真实着色)
 return float3(1.0,1.0,1.0);
}
// 3D噪声公共库: hash33/perlin3D/fbm3 (与cs/fs粒子shader同源统一)
#include "hlsl/common/noise.hlsl"

// VS 输出 (与 fs_particle_mesh.hlsl 的 PsoIn 逐字段一致; flat→nointerpolation)
struct PsoOut {
    float4 pos : SV_POSITION;
    float2 vUV : TEXCOORD0;
    float4 vColor : TEXCOORD1;
    nointerpolation int vTexIdx : TEXCOORD2;
    float vLifeRatio : TEXCOORD3;
    float vGlow : TEXCOORD4;
    float vLight : TEXCOORD5;
    float vRim : TEXCOORD6;
    float vBlink : TEXCOORD7;
    float vNearFade : TEXCOORD8;                 // 接近镜头淡出因子 (1=正常, 0=完全淡出)
    nointerpolation uint vType : TEXCOORD9;
    nointerpolation int vAtlasColor : TEXCOORD10;
    float3 vLocalPos : TEXCOORD11;
    float3 vNormalVS : TEXCOORD12;               // 顶点法线(视图空间, 已含roll/pitch/camPitch)
    float3 vNormalTrueVS : TEXCOORD13;           // 真实几何法线(盘面钳制前快照, 同链旋转) — FS软件背面剔除
    float3 vTangentVS : TEXCOORD14;              // 切线(视图空间) — mesh X方向经旋转
    float3 vBitangentVS : TEXCOORD15;            // 副切线(视图空间) — mesh Y方向经旋转
    float vSplash : TEXCOORD16;
    float3 vVel : TEXCOORD17;                    // 物理速度 → 体积平流
    float vSeed : TEXCOORD18;
    float vFishFin : TEXCOORD19;                 // 内置鱼静止位姿鳍标(1=鳍/尾). 本mesh背/胸/臀与身体同utag, 不能靠UV分
    float vAge : TEXCOORD20;                     // 1-lifeRatio
    float vInitLife : TEXCOORD21;                // initLife(秒) — 供FS计算固定时间淡入淡出
    float2 vImpact : TEXCOORD22;                 // 撞击方向 (雨飞溅偏置)
    float vImpactStr : TEXCOORD23;               // 撞击/羽流强度 (shapeParam)
    nointerpolation float4 vEmLight : TEXCOORD24;// [lightDirRoll, lightDirPitch, lightDirStr, envAmbientCoef]
    nointerpolation float vCamPitch : TEXCOORD25;// 视角俯仰角(弧度) — FS光源世界固定用
    nointerpolation float4 vEmAniso : TEXCOORD26;// [anisoR, anisoG, anisoB, anisoStrength]
    nointerpolation float4 vEmNormal : TEXCOORD27;// [normalMapOn, normalStrength, breezeScale, airwaveScale]
    nointerpolation float vWindDrv : TEXCOORD28; // 本粒子emitter的drive(0~1): |面板风|×风感度/12 与 外部风 取大
    nointerpolation float2 vWindDir : TEXCOORD29;// 合成风向(单位向量, 世界X右Y上; 含微风+声浪)
    float3 vMeshPos : TEXCOORD30;                // 模型绑定空间位置(roll/pitch/世界朝向前) — FS红锦鲤3D球矢量眼绘制用
    float vUnder : TEXCOORD31;                   // 海洋水下权重 (#9888): 0=水上(直绘层) 1=水下(折射层), 按粒子3D位置判定
};

PsoOut VSMain(uint gl_VertexID : SV_VertexID, uint gl_InstanceID : SV_InstanceID)
{
    PsoOut o = (PsoOut)0;   // GLSL 早退路径未赋值 varying 为未定义; DX 侧零初始化(离屏丢弃, 零视觉影响)
    // out varying 局部镜像 (与GLSL同名; @LUA_INJECT 注入体直接读写这些名字)
    float2 vUV; float4 vColor; int vTexIdx;
    float vLifeRatio; float vGlow; float vLight; float vRim;
    float vBlink;
    float vNearFade;   // 接近镜头淡出因子 (1=正常, 0=完全淡出)
    uint vType;
    int vAtlasColor;
    float3 vLocalPos;
    float3 vNormalVS;     // 顶点法线(视图空间, 已含roll/pitch/camPitch)
    float3 vNormalTrueVS; // 真实几何法线(盘面钳制前快照, 同链旋转) — FS软件背面剔除
    float3 vTangentVS;    // 切线(视图空间) — mesh X方向经旋转
    float3 vBitangentVS;  // 副切线(视图空间) — mesh Y方向经旋转
    float vSplash;
    float3 vVel;          // 物理速度 → 体积平流
    float vSeed;
    float vFishFin;     // 内置鱼静止位姿鳍标(1=鳍/尾). 本mesh背/胸/臀与身体同utag, 不能靠UV分
    float vAge;         // 1-lifeRatio
    float vInitLife;    // initLife(秒) — 供FS计算固定时间淡入淡出
    float2 vImpact;       // 撞击方向 (雨飞溅偏置)
    float vImpactStr;   // 撞击/羽流强度 (shapeParam)
    float4 vEmLight;     // [lightDirRoll, lightDirPitch, lightDirStr, envAmbientCoef]
    float vCamPitch;   // 视角俯仰角(弧度) — FS光源世界固定用
    float4 vEmAniso;     // [anisoR, anisoG, anisoB, anisoStrength]
    float4 vEmNormal;    // [normalMapOn, normalStrength, breezeScale, airwaveScale]
    float vWindDrv;    // 本粒子emitter的drive(0~1): |面板风|×风感度/12 与 外部风 取大
    float2  vWindDir;    // 合成风向(单位向量, 世界X右Y上; 含微风+声浪)
    float3 vMeshPos;
    // 模型绑定空间位置(roll/pitch/世界朝向前) — FS红锦鲤3D球矢量眼绘制用
    // 海洋水下权重 (#9888): 0=水上(直绘层) 1=水下(折射层), 按粒子3D位置判定
    float vUnder;

{
    // per-emitter varying默认值 (两处早退return路径也会写undefined — 统一先赋)
    vEmLight=float4(0.0,0.0,0.0,0.0); vEmAniso=float4(0.0,0.0,0.0,0.0); vEmNormal=float4(0.0,0.0,0.0,0.0); vFishFin=0.0;
    // GPU-driven: 实例→压缩后的活粒子索引 (compact CS 每帧生成)
    int pi=(int)meshIdx[gl_InstanceID];
    // bitonic排序填充槽哨兵=0xffffffff → 剔除 (防particleData越界读)
    if(pi==int(0xFFFFFFFFu)){
    // 哨兵槽 → 离屏丢弃 (bitonic排序填充的无效槽位)
    o.pos=float4(0,-10,1,1);o.vUV=float2(0,0);o.vColor=float4(0,0,0,0);o.vTexIdx=0;o.vLifeRatio=0;o.vGlow=0;o.vLight=0;o.vCamPitch=0;o.vRim=0;o.vBlink=1.0;o.vType=99u;o.vAtlasColor=0;o.vVel=float3(0,0,0);o.vSeed=0.0;o.vAge=0.0;o.vImpact=float2(0,0);o.vImpactStr=0.0;o.vWindDrv=0.0;o.vWindDir=float2(0.0,0.0);return o;
    }
    int base=pi*32; // 每粒子32f(8*vec4=128B, 尾部extra2/extra3=扩展自定义状态槽)
    float typeF=pdF(base+16);
    float life=pdF(base+7);
    float initLife=pdF(base+10);
    vLocalPos=float3(0,0,0); vSplash=0.0;
     int ft=(int)typeF;
      // 深度模式分流(#2077): depthMode类型的不透明粒子(alpha≥0.5)由真深度
      // pass(uCurrentType==-3)绘制, 合并pass(-1)剔除防双绘; 半透明粒子
      // (玻璃/低alpha态)仍走合并pass透明混合 — 材质透明度自动分流
      bool opqMesh = (uTypeDepthMode(min((uint)ft, 63u)) == 1)
                  && (pdF(base + 20) >= 0.5);
      // 动态鱼类别(≥17且行为域6)由鱼类专属pass绘制(fishIdx列表+z-test,
      // uCurrentType=-2), 合并pass(-1)剔除防双绘
      bool dynFishX = ((uint)ft >= 17u) && (uBehaviorAlias(min((uint)ft, 63u)) == 6u)
                   && (uCurrentType != -2);
       // 内置t6同理 — 鱼类专属pass(-2)豁免, 合并pass(-1)剔除防双绘
       // (双绘=鱼pass真z-test正确遮挡被合并pass无深度重画覆盖 → 远侧鳍/尾盖回体表)
       if(life<=0.0
        ||(uCurrentType>=0&&ft!=uCurrentType)
        ||(uCurrentType==-3&&!opqMesh)
        ||(uCurrentType==-1&&(ft==6||ft==3||ft==8||ft==9||ft==10||ft==13||ft==14||ft==15||dynFishX||opqMesh))){
     // life耗尽/类型不匹配 → 离屏丢弃
     // t3纸片移出合并pass — 深折V形粒子间排序键(-z)接近, bitonic结果随
     // compact顺序每帧翻转→交替覆盖闪烁(z-fighting) → 纸片专属真深度pass(硬遮挡)
     o.pos=float4(0,-10,1,1);o.vUV=float2(0,0);o.vColor=float4(0,0,0,0);o.vTexIdx=0;o.vLifeRatio=0;o.vGlow=0;o.vLight=0;o.vCamPitch=0;o.vRim=0;o.vBlink=1.0;o.vType=99u;o.vAtlasColor=0;o.vVel=float3(0,0,0);o.vSeed=0.0;o.vAge=0.0;o.vImpact=float2(0,0);o.vImpactStr=0.0;o.vWindDrv=0.0;o.vWindDir=float2(0.0,0.0);return o;
    }
     // 动态类型: ti 保持**原始类型**(meshInfo[ti] 每类型自有mesh命名空间;
     // 行为域 type 经 uBehaviorAlias 重映射, mesh寻址不受重映射影响)
     int ti=clamp(uCurrentType>=0?uCurrentType:(int)typeF,0,63);
     int sv=meshInfo[ti].x,nv=meshInfo[ti].y;
     // 非均匀变体偏移表 —
     // 表布局[type*258+v](v=0..255)=本type展开顶点流内相对偏移, [256]=末项总数,
     // [257]=max变体展开数; 变体域扩至256(动态注册类型大变体域)
     // meshInfo[ti].z<0(=表模式) → 表模式: sv加表值, nv=相邻偏移差,
     // 各变体顶点数/tri数完全自由; z>0时保持均匀步长模式(零破坏兼容)
     float texIdxF_early = pdF(base+17);   // 提前: 变体表寻址需要
     // 变体号统一寻址 fvidx = texIdx - uTexBase[ti] (无域类型=0)
     int tbV = uTexBase(ti);
     int fvidx = (tbV >= 0) ? clamp((int)texIdxF_early - tbV, 0, 255) : 0;
     // own-domain优先 — 动态域类型(registry register_type分配的连续槽段
     // base≥uDynTexBase)的 texIdx∈[tbV, tbV+varDom)时直接 texIdx-tbV 即变体号;
     // 仅内置类型域(base<uDynTexBase)的 texIdx 落动态域才走共享池10-15映射
     {
         int varDom = uTypeVariantCount(ti);
         float dynB = float(uDynTexBase);
         if(texIdxF_early >= dynB && float(tbV) >= 0.0 &&
            (varDom <= 0 || texIdxF_early >= float(tbV) + float(varDom)))
             fvidx = clamp((int)texIdxF_early - (uDynTexBase - 10), 10, 15);
     }
     // 鱼=单chunk基础mesh(fish_mesh_data.h) — 变体差异走程序化贴图+
     //        非均匀缩放, mesh变体表仅1项(集群5-9由cs_emit映射渲染texIdx 62-66)
     // z<0 ⟺ 表模式(variantOffsets存在) — 解除32类型容量限制
     bool varTab = (meshInfo[ti].z < 0);
     if(varTab){
         // mesh变体数(meshInfo.z=-N)小于贴图变体域时钳到有效mesh变体 —
         // 鱼群=单chunk基础mesh(1变体, 物种差异=VS kFishScale缩放+程序化皮肤)而粒子
         // 携带物种渲染texIdx 62-66(fvidx 0-4): 统一寻址后fvidx≥1查零宽偏移
         // (nv=v1-v0≤0)→全部顶点离屏丢弃="只有小鱼(fvidx0)显示, 其他鱼/鱼群全部
         // 不可见。钳位后全物种共用唯一基础mesh正常渲染; 鸟/雹/昆虫10变体表
         // fvidx 0-9不受影响; Lua set_mesh表短于随机变体域时渲染末变体而非隐形。
         // (mvidx独立副本: fvidx另有纸片pvariant等后续消费, 禁污染)
         int meshVarCnt = -meshInfo[ti].z;
         int mvidx = (meshVarCnt > 0 && fvidx >= meshVarCnt) ? meshVarCnt - 1 : fvidx;
         int v0 = meshVarOff[ti*258+mvidx];
         int v1 = (mvidx < 255) ? meshVarOff[ti*258+mvidx+1] : meshVarOff[ti*258+256];
         sv += v0;
         nv = v1 - v0;
     } else {
         if(meshInfo[ti].z > 0 && (ti==16 || ti==5 || ti==8 || ti==6)) nv = meshInfo[ti].z;
     }
     if(nv<=0){o.pos=float4(0,-10,1,1);o.vBlink=1.0;o.vWindDrv=0.0;o.vWindDir=float2(0.0,0.0);return o;}
     // 单draw-call: 顶点超出该type(本变体)的mesh范围时跳过
     if(gl_VertexID>=(uint)nv){o.pos=float4(0,-10,1,1);o.vUV=float2(0,0);o.vColor=float4(0,0,0,0);o.vTexIdx=0;o.vLifeRatio=0;o.vGlow=0;o.vLight=0;o.vCamPitch=0;o.vRim=0;o.vBlink=1.0;o.vType=99u;o.vAtlasColor=0;o.vVel=float3(0,0,0);o.vSeed=0.0;o.vAge=0.0;o.vImpact=float2(0,0);o.vImpactStr=0.0;o.vWindDrv=0.0;o.vWindDir=float2(0.0,0.0);return o;}
         int vi=(int)gl_VertexID;
        // 雪flake(hv0-3) billboard化 — mesh薄盘随机翻滚永远侧对镜头
        // (呈"扁扁一条斜线"), gl_VertexID<6构造面向相机quad, 忽略mesh顶点d0/d1;
        // vUV四角映射[0,1]² 六芒星贴图直采; vi>=6出屏丢弃。
        // 雪雹pass二分 (uHailPassMode: 1=仅flake quad/无深度, 2=仅mesh变体/写深度)
        // flake是平面billboard, 与stale深度互相冲突(随机杀片元) → 独立无深度通道
        bool flakeBB = (ti==8 && clamp((int)texIdxF_early-uTexBase(8),0,9)<=3);
        if(uHailPassMode==1 && !(flakeBB && vi<6)){
            o.pos=float4(0,-10,1,1);o.vUV=float2(0,0);o.vColor=float4(0,0,0,0);o.vTexIdx=0;o.vLifeRatio=0;o.vGlow=0;o.vLight=0;o.vCamPitch=0;o.vRim=0;o.vBlink=1.0;o.vType=99u;o.vAtlasColor=0;o.vVel=float3(0,0,0);o.vSeed=0.0;o.vAge=0.0;o.vImpact=float2(0,0);o.vImpactStr=0.0;o.vWindDrv=0.0;o.vWindDir=float2(0.0,0.0);return o;
        }
        if(uHailPassMode==2 && flakeBB){
            o.pos=float4(0,-10,1,1);o.vUV=float2(0,0);o.vColor=float4(0,0,0,0);o.vTexIdx=0;o.vLifeRatio=0;o.vGlow=0;o.vLight=0;o.vCamPitch=0;o.vRim=0;o.vBlink=1.0;o.vType=99u;o.vAtlasColor=0;o.vVel=float3(0,0,0);o.vSeed=0.0;o.vAge=0.0;o.vImpact=float2(0,0);o.vImpactStr=0.0;o.vWindDrv=0.0;o.vWindDir=float2(0.0,0.0);return o;
        }
        float3 mpos; float2 muv; float3 mnor=float3(0,0,0); float3 mnorTrue=float3(0,0,0);
        if(flakeBB){
            if(vi>=6){
    o.pos=float4(0,-10,1,1);o.vUV=float2(0,0);o.vColor=float4(0,0,0,0);o.vTexIdx=0;o.vLifeRatio=0;o.vGlow=0;o.vLight=0;o.vCamPitch=0;o.vRim=0;o.vBlink=1.0;o.vType=99u;o.vAtlasColor=0;o.vVel=float3(0,0,0);o.vSeed=0.0;o.vAge=0.0;o.vImpact=float2(0,0);o.vImpactStr=0.0;o.vWindDrv=0.0;o.vWindDir=float2(0.0,0.0);return o;
            }
            // quad角点: (0,1,2)/(3,4,5) 两三角 覆盖[-0.5,+0.5]²
            // (if-else链构造: 部分驱动对const数组动态索引退化→顶点塌缩成点→0像素)
            float2 qc;
            if(vi==0)      qc=float2(-0.5,-0.5);
            else if(vi==1) qc=float2( 0.5,-0.5);
            else if(vi==2) qc=float2( 0.5, 0.5);
            else if(vi==3) qc=float2(-0.5,-0.5);
            else if(vi==4) qc=float2( 0.5, 0.5);
            else           qc=float2(-0.5, 0.5);
            mpos=float3(qc,0.0);
            muv=qc+0.5;                            // UV[0,1]² → 六芒星贴图直采
            mnor=float3(0.0,0.0,1.0);              // 恒面向相机(+Z), 平面自旋不改变法线
        } else {
            float4 d0=meshVerts[(sv+vi)*2];
            float4 d1=meshVerts[(sv+vi)*2+1];
            mpos=d0.xyz; muv=float2(d0.w,d1.x); mnor=d1.yzw; mnorTrue=mnor;
        }
        float3 pos=float3(pdF(base+0),pdF(base+1),pdF(base+2));
        // === 视角俯仰 (家族A旋转相机=旋转pos+mesh, 鱼/体积类只旋转mesh) ===
        // 视角参数 0=俯视(从上往下看), 0.5=平视(水平观察), 1=仰视(从下往上看)
        //           以0.5平视为基准对齐昆虫渲染和飞行的坐标系
        // 数据来源: per-emitter — 粒子归属emitter的viewParams.x (视角滑条per-slot,
        //           禁止全局: 全局uniform会导致"调一个粒子视角所有粒子都变");
        //           无归属(emId越界)回退uViewAngle (仅特写/benchmark路径)
        // 原理: camPitchAng是绕X轴的旋转角度, 作用于mesh顶点(下方L1421 Step3);
        //       家族A(叶/瓣/蒲/纸/鸟/雹/昆虫/动态非鱼)同时旋转
        //       粒子位置pos(下方块) → pos+mesh整体刚体旋转=相机俯仰(参照烟花);
        //       鱼(物理屏幕面自适应)/体积类(pos锚定屏幕)只转mesh保持原观感
        // 正确性: t=0→ang=+π/2(绕X轴+90°=俯视), t=0.5→ang=0(不旋转=平视), t=1→ang=-π/2(仰视)
        float camPitchAng = 0.0;
        float camEffAng = 0.0;       // 真3D: 鱼位置环绕角 = θ−锚角(见下)
        float fishAnchorAng = 0.0;   // 真3D: 鱼家族【锚点世界系】恒定角
                                     //   (水面鱼90°/鱼缸·特写0° — heading/CS行为同源)
        float fishWaterF = 0.0;      // 水面鱼标志 (折射/俯视/FS变暗共用)
        {
            int emIdVa = (int)pdF(base+21);
            float vaT = uViewAngle;
            if(emIdVa >= 0 && emIdVa < uEmitterWindCount)
                vaT = emitters[emIdVa].viewParams.x;
            // 水面鱼 (发射器锚点在水面线框/图片水面内): 强制俯视 (俯视=盘面对相机)
            if(emIdVa >= 0 && emIdVa < uEmitterWindCount)
                fishWaterF = emitters[emIdVa].viewParams.y;
            // type=6(鱼群) 且水面鱼 → 视角俯仰参数默认0纯俯视
            // (滑条未动(默认)时水面鱼用0;
            //  用户显式调整视角滑条后完全尊重用户值 —
            //  默认值语义非强制; 覆盖哨兵=旧默认0.5, 新CPU默认0天然满足)
            float typeHere = pdF(base+16);
            // 动态类型: 鱼类视角门控按行为域查表(alias==6) — 内置6与
            // 动态注册的鱼类别(behavior=6)统一生效; 非鱼动态类别不受影响
            uint thDomVa = uBehaviorAlias(min((uint)(typeHere + 0.5), 63u));
            bool fishVa = (thDomVa == 6u);
            float t=clamp(vaT,0.0,1.0);
            if(fishVa){
                // showcase特写(viewParams.w>0.5): t=0.5侧视保旧特写观感
                float cvwVa = (emIdVa >= 0 && emIdVa < uEmitterWindCount)
                              ? emitters[emIdVa].viewParams.w : 0.0;
                if(cvwVa > 0.5) t = 0.5;
                else if(fishWaterF > 0.5 && abs(vaT - 0.5) < 0.001) t = 0.0;
            }
            // 分段线性插值: [0,0.5)→[+90°,0°], [0.5,1]→[0°,-90°]
            camPitchAng=(t<0.5)?lerp(1.5708,0.0,t*2.0):lerp(0.0,-1.5708,(t-0.5)*2.0);
            // 17=静态mesh域(register_type behavior=Count): 恒平视θ=0 —
            // pos锚定屏幕平面+mesh/法线零旋转, 家族A环绕相机/视角滑条无效
            if(thDomVa == 17u) camPitchAng = 0.0;
            float ca=cos(camPitchAng), sa=sin(camPitchAng);
            // === 鱼=真3D环绕相机(刚体一致) ===
            // 鱼世界系=水面xy+z水深(内置鱼群锚90°系) — 全鱼(含动态
            // 鱼缸)锚恒90°, 特写展台锚0°(屏面展示系)。真3D环绕(纯相机语义):
            //   pos_view = Rx(θ−anchor)·pos_world (仅位置排布环绕)
            //   body_view = Rx(θ−anchor)·[Rx(anchor)·Ry(yawW)·Rx(pitchW)·local]
            //             = Rx(camEffAng)·body_world — 顶点与pos同view刚体变换,
            //     与mesh终角Rx(θ)恒等(θ−anchor+anchor=θ), 数学等价纯相机。
            //   yawW/pitchW=世界heading(锚系恒定, 不读实时θ) → 体轴≡游向, 任意视角
            //   刚体一致(heading须按锚角常量旋转, 禁按实时θ重算=头恒贴屏幕的伪3D;
            //   mesh用锚角丢相对旋转=游向乱套 — 均勿复蹈)。
            // 默认(θ=anchor)恒等 → 全鱼类默认观感逐像素零回归。
            if(fishVa){
                float cvwE = (emIdVa >= 0 && emIdVa < uEmitterWindCount)
                              ? emitters[emIdVa].viewParams.w : 0.0;
                // 锚角按行为域统一 — 全鱼锚90°(世界系水面xy+z水深);
                // 特写展台(viewParams.w>0.5)=屏面侧视展示 → 锚0°。
                fishAnchorAng = (cvwE > 0.5) ? 0.0 : 1.5708;
                camEffAng = camPitchAng - fishAnchorAng;
            }
            // === 视角=环绕相机(参照烟花) ===
            // 语义: 以场景中心(世界原点=屏心, z=0)为旋转中心、中心到相机
            // 距离cameraDist(下方投影块, =camH*2)为半径旋转【相机位置】, 镜头恒朝向
            // 中心(look-at)。数学等价: 相机绕中心转φ ≡ 世界绕中心刚体旋转Rx(−φ)而
            // 相机保持默认位(0,0,cameraDist)看向中心 — 视坐标三轴严格相等
            // (y_v=[Rx·P].y, z_v=D−[Rx·P].z, x不变)。本块实现等价式右端:
            // 家族A(行为域∉{6鱼,7雨,9电,10火,11云,12烟,14水花,15水波})粒子pos是
            // 真实3D布置(屏幕中心系xy+z真实纵深), 与mesh(下方camPitch块)用
            // 同一Rx(camPitchAng)旋转pos → pos+mesh整体刚体旋转=环绕相机, 与烟花
            // billboard路径同机制(vs_particle.hlsl视角块旋转pos)。
            // t=0俯视→相机至正上方(0,D,0)朝下看; t=1仰视→正下方朝上看;
            // depthShift(pos.z·sa·0.3)视差近似hack, 家族A内被真旋转取代。
            // 排除(保持现状, 防破坏默认效果):
            //   鱼(域6): 真3D环绕(见上) — 位置Rx(camEffAng)环绕+mesh同角(view刚体),
            //   统一世界系(水面xy+z水深);
            //   体积类(7/9/10/11/12/14/15): pos锚定屏幕(火/烟/云贴发射器), z是
            //   ±8px分层带(假深度), 旋转pos会脱离锚点/塌缩 → 保留原depthShift。
            // 默认0.5→camPitchAng=0→恒等 → 全类型默认观感零变化。
            bool volDomVa = (thDomVa==7u||thDomVa==9u||thDomVa==10u||thDomVa==11u
                          ||thDomVa==12u||thDomVa==14u||thDomVa==15u);
            if(!fishVa && !volDomVa){
                float y2 = pos.y*ca - pos.z*sa;
                float z2 = pos.y*sa + pos.z*ca;
                pos = float3(pos.x, y2, z2);
            } else {
                // 视角=纯相机: 鱼world姿态恒定, 仅环绕view变换(下)
                if(fishVa && abs(camEffAng) > 1e-6){
                    float ceE=cos(camEffAng), seE=sin(camEffAng);
                    float fyE = pos.y*ceE - pos.z*seE;
                    float fzE = pos.y*seE + pos.z*ceE;
                    pos = float3(pos.x, fyE, fzE);
                }
            }
            vCamPitch = camPitchAng;   // 传给FS光源世界固定变换(mesh随θ旋转)
            // 远侧成对鳍镜像已废除: 鱼pass真z-test+合并pass防双绘下,
            // 远侧鳍被身体按深度正确硬遮挡, 无需镜像叠加
        }
        float size=pdF(base+3);
        float roll=pdF(base+8),pitch=pdF(base+9);
        float shapeParam=pdF(base+14); // angVel.z = aspect ratio or flatness
        float seed=pdF(base+13);       // angVel.y = seed
        vLifeRatio=life/initLife;
        vAge=1.0-vLifeRatio;
        vSeed=seed;
        vVel=float3(pdF(base+4),pdF(base+5),pdF(base+6));
        // === Per-particle shape deformation ===
        uint type=(uint)typeF;
        // 动态类型: 行为域重映射(查表) — 动态注册类型(register_type
        // behavior=X)的全部 type==Xu 行为/渲染分支(kFishScale morph/摆尾/皮肤
        // 光照)自动生效; vType=type ⇒ FS同样收到行为域(FS零改动);
        // uTypeVfx[type]与CPU端per-type数组按重映射后索引对齐。
        // mesh寻址ti用**原始typeF**(上文, meshInfo[ti]自有命名空间)不受此影响。
        type = uBehaviorAlias(min(type, 63u));
        // 烟/雾: w=随机上限; 每粒子用 seed 映射到 [30%,100%], 滑条立刻生效
        if(type==11u || type==12u){
            if(type==12u){
                // 烟雾: size=CS物理累积值(含按年龄扩散生长); VS只做临终微胀
                // (禁用 szHi 重算覆盖 — 那会丢弃「扩散速度」按存续时间的生长)
            } else {
                float szHi=max(uTypeVfx[type].w, 0.0);
                float tSz=frac(seed*0.01713+seed*0.00137);
                size=lerp(szHi*0.30, szHi, tSz);
                size=clamp(size, 0.0, 1000.0);
            }
            // 临终微胀: 消散时略散开, 配合 alpha 缓出, 避免「啪」灭
            // 与寿命后25%淡出对齐的微胀
            float fadeOut=smoothstep(0.0, 0.25, vLifeRatio);
            fadeOut=fadeOut*fadeOut*(3.0-2.0*fadeOut);
            size *= lerp(1.22, 1.0, fadeOut);
        }
        float texIdxF = pdF(base+17);
        float seedN = frac(sin(seed*0.013)*43758.5453);

        // 昆虫per-emitter参数: 按粒子发射器索引(extra.y)取本发射器的vfx/光照/各向异性/法线
        // 多昆虫发射器(不同variant)不再共享typeVfx_[16]/typeLight_[16]等被最后写入者覆盖的per-type值
        // 光照角度/强度/环境光 per-emitter 扩展到【所有类型】 —
        // 全部类型VS/FS按粒子归属emitter读取 (表仅越界回退)
        float4 emVfx = uTypeVfx[16];   // 回退: per-type表 (单发射器/越界时行为一致)
        {
            int emId = (int)pdF(base+21); // extra.y = 发射器索引
            if(emId >= 0 && emId < uEmitterWindCount){
                if(type==16u){
                    emVfx = float4(emitters[emId].velParams.w,   // x=vfxA 翅膀频率
                                 emitters[emId].velParams.y,   // y=vfxB 发光强度
                                 emitters[emId].velParams.z,   // z=vfxC 鼠标吸引
                                 uTypeVfx[16].w);
                }
                vEmLight  = emitters[emId].lightParams;
                vEmAniso  = emitters[emId].anisoParams;
                vEmNormal = emitters[emId].normalWind;
            } else {
                int ti = (int)type;
                vEmLight  = uTypeLight[ti];
                vEmAniso  = uTypeAniso[ti];
                vEmNormal = uTypeNormalWind[ti];
            }
        }

        if(type<=1u){
            // 叶子/花瓣: shapeParam=aspect ratio(width/length)
            float aspect = clamp(shapeParam, 0.1, 1.5);
            mpos.x *= aspect;
            // 卷曲随seed变化: 每个粒子有不同的卷曲度 (0.5~1.8倍)
            float curlVar = 0.5 + seedN * 1.3;
            mpos.z *= curlVar;
            // 纵向弯曲: 叶尖更明显下垂 (宽叶比细长叶下垂更显著)
            float bendV = muv.y*2.0-1.0;
            float longBend = bendV*bendV * (0.3 + seedN*0.5) * lerp(0.4, 1.0, smoothstep(0.2, 0.8, aspect));
            mpos.z += longBend;
            // 横向不对称卷曲 (模拟叶子自然一侧弯曲更多)
            float asymCurl = (seedN-0.5) * 0.15;
            mpos.z += muv.x * asymCurl * 2.0;
            // 扭曲: 沿长度方向轻微扭转 (真实落叶特征)
            float twist = sin(muv.y*3.14 + seedN*6.28) * 0.05;
            mpos.x += twist * (1.0-aspect*0.5);
            mnor = normalize(float3(mnor.xy * curlVar, mnor.z + longBend*0.3));
            // 细长叶增加纵向波浪
            if(aspect < 0.35){
                float wave = sin(muv.y*6.28 + seedN*6.28) * 0.10;
                mpos.z += wave * (1.0-aspect/0.35);
            }
        }

        if(type==2u){
            // === 蒲公英: 8+种形态, 根据texIdx变体变形 ===
            // 变体= texIdx - TEX_DAND_BASE(22), 取值0~9
            int variant = clamp((int)texIdxF - 22, 0, 9);

            // 变体配置:
            // 0: 球形中等绒毛+柄  1: 半球长绒毛+柄  2: 盘形稀疏长绒毛+柄
            // 3: 伞形稀疏+种子     4: 球形稀疏      5: 团状杂乱
            // 6: 密绒毛            7: 宽伞无种子    8: 中伞无种子  9: 窄伞无种子
            static const int showStemArr[10] = {1,1,1,0,0,0,0,0,0,0};
            static const int showSeedArr[10] = {0,0,0,1,0,0,0,0,0,0};
            static const int modeArr[10]     = {0,1,2,3,0,0,0,3,3,3};
            static const float fanAngArr[10] = {3.14,3.14,3.14,1.2,3.14,3.14,3.14,1.4,0.9,0.5};
            static const float skipArr[10]   = {0.0,0.0,0.3,0.3,0.4,0.0,0.0,0.3,0.3,0.3};
            static const float lenArr[10]    = {0.8,1.0,1.0,0.9,1.0,0.7,0.6,0.9,0.9,0.9};
            static const float bendArr[10]   = {0.05,0.08,0.03,0.03,0.04,0.2,0.08,0.04,0.03,0.03};

            bool vis = true;
            float utag = muv.x;

            if(utag <= 1.0){
                // === 绒毛顶点 (u=0基部 ~ u=1末端) ===
                float3 ndir = normalize(mnor);
                int mode = modeArr[variant];

                if(mode==1){ // hemisphere: 仅上半球
                    if(ndir.y < -0.1) vis=false;
                } else if(mode==2){ // disc: 赤道带
                    if(abs(ndir.y) > 0.35) vis=false;
                } else if(mode==3){ // fan: 锥形
                    if(ndir.y < cos(fanAngArr[variant])) vis=false;
                }

                // 稀疏过滤: 使用确定性hash
                if(vis && skipArr[variant] > 0.01){
                    float fh = frac(sin(dot(ndir, float3(127.1,311.7,74.7))) * 43758.5453);
                    if(fh < skipArr[variant]) vis=false;
                }

                if(vis){
                    // 长度缩放: 沿径向方向缩放, 保持绒毛宽度不变
                    // 分解mpos为径向分量和切向分量(宽度)
                    float3 radial = ndir * dot(mpos, ndir);  // 径向(沿绒毛长度方向)
                    float3 tangent = mpos - radial;           // 切向(绒毛宽度方向)
                    mpos = radial * lenArr[variant] + tangent;
                    // 弯曲: 末端横向偏移
                    float bendN = sin(muv.x*4.0 + seedN*8.0) * bendArr[variant];
                    float3 perp = normalize(cross(ndir, float3(0.01,1.0,0.01)));
                    mpos += perp * bendN * muv.x;
                    mnor = normalize(mpos + float3(0.001,0.001,0.001));
                }
            } else if(utag >= 2.0 && utag < 3.0){
                // === 柄 ===
                if(showStemArr[variant] == 0) vis=false;
            } else if(utag >= 3.0){
                // === 种子 ===
                if(showSeedArr[variant] == 0) vis=false;
            }
            // 核心(utag~1.5): 始终可见

            if(!vis){
                o.pos = float4(0,-10,1,1);
                o.vUV=float2(0,0); o.vColor=float4(0,0,0,0); o.vTexIdx=0;
                o.vLifeRatio=0; o.vGlow=0; o.vLight=0; o.vCamPitch=0; o.vRim=0; o.vType=99u;
                o.vWindDrv=0.0; o.vWindDir=float2(0.0,0.0);
                return o;
            }
        }

        if(type==3u){
            // === Paper: 10内置+6动态变体, 报纸→纸屑; 外形参数改读variantParams
            //    SSBO(Lua可实时改); CPU端已上传registry内置默认(=旧硬编码表, 零回归)
            int pvariant = fvidx;              // = clamp(texIdxF-32, 0, 15)
            float4 psh = varParams[3*1024 + pvariant*4 + 0];   // (mode, aspect, scale, bend)
            float4 pUser = varParams[3*1024 + pvariant*4 + 3]; // user通道(lua注入代码消费)
            float asp = psh.y;
            float scl = psh.z;
            int mode = (int)(psh.x + 0.5);
            float bend = psh.w;

            mpos.x *= asp;
            mpos.xy *= scl;
            mpos.z *= (0.3 + seedN * 0.5);

            if(mode==1){
                // Triangle: cut one corner
                float cutDir = glMod((float)pvariant, 2.0) > 0.5 ? 1.0 : -1.0;
                if(muv.y > 0.7 && muv.x * cutDir > 0.0){
                    // clip upper-right or upper-left corner
                    float t = (muv.y - 0.7) / 0.3;
                    mpos.x -= sign(mpos.x) * t * scl * 0.5;
                }
            } else if(mode==2){
                // Torn edges: irregular boundary
                float tear = perlin3D(float3(muv.x*8.0, muv.y*8.0, seed*0.1)) * 0.15;
                mpos.x += tear;
                mpos.y += perlin3D(float3(muv.x*6.0+17.0, muv.y*6.0, seed*0.1)) * 0.1;
            } else if(mode==3){
                // Small scrap: crumpled
                mpos.z += perlin3D(float3(muv.x*12.0, muv.y*12.0, seed*0.2)) * 0.2;
                mpos.x += perlin3D(float3(muv.x*10.0+5.0, muv.y*10.0, seed*0.2)) * 0.08;
            } else if(mode==4){
                // 不规则多边形 — 径向谐波边界R(θ)(2/3/5次,
                // seed驱动相位)超界顶点径向收缩 → 硬边多角碎片轮廓, 每片形状都不同
                // (mpos已含asp/scl缩放 → 边界为矩形内缩R比例的多边形; 4x4细分
                //  mesh棱角=多边形特征而非缺陷)
                float ang4 = atan2(mpos.y, mpos.x);
                float r4   = length(mpos.xy);
                // 矩形边界半径(角度相关): x∈±asp*scl, y∈±scl
                float rB4  = 1.0 / max(abs(cos(ang4)) / max(asp*scl, 1e-4),
                                       abs(sin(ang4)) / max(scl, 1e-4));
                float n4a = frac(sin(seed*0.0173)*43758.5453);
                float n4b = frac(sin(seed*0.0291)*43758.5453);
                float R4 = 0.80 + 0.15*sin(ang4*2.0 + n4a*6.2832)
                                + 0.10*sin(ang4*3.0 - n4b*6.2832)
                                + 0.05*sin(ang4*5.0 + n4a*12.566);
                R4 = clamp(R4, 0.45, 1.0);
                if(r4 > R4 * rB4) mpos.xy *= (R4 * rB4) / max(r4, 1e-4);
            } else if(mode==5){
                // 真三角形 — muv.y>0.3起x向中轴平方收缩(顶点
                // 归零) + seed随机歪斜 → 下宽上尖三角碎片(每片尖角偏移不同)
                float t5 = clamp((muv.y - 0.3) / 0.7, 0.0, 1.0);
                mpos.x *= (1.0 - t5*t5);
                float sk5 = frac(sin(seed*0.0437)*43758.5453) - 0.5;
                mpos.x += sk5 * t5 * t5 * scl;
            }
            // Slight random bend for all — bend>0时覆盖随机弯曲量(每变体可调)
            float bendV = muv.y*2.0-1.0;
            float bendAmt = (bend > 0.001) ? bend : (0.1 + seedN*0.2);
            mpos.z += bendV*bendV * bendAmt;
            mnor = normalize(float3(mnor.xy, mnor.z + 0.3));
        }

        if(type==8u && !flakeBB){
            // 雪雹: 冰雹(hv4/5)+陨石(hv6-9) mesh形变 (flake已billboard化不走此路径)
            // 冰雹: 拉伸+bump软面 / 陨石: 粗粝沟壑+随机弹道拉伸+灼热脉动
            int hv=clamp((int)texIdxF-uTexBase(8),0,9);
            float irreg=clamp(uTypeVfx[8].z,0.0,1.5);
            float bump;
            if(hv<=5){
                // 冰雹: 软面不规则
                float sx[10]={1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00};
                float sy[10]={1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00};
                float sz[10]={1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00};
                if(hv==4){ sx[hv]=0.96; sy[hv]=1.05; }                    // 圆砾雹: 微纵横差
                else     { sx[hv]=1.04; sy[hv]=0.94; sz[hv]=1.04; }       // 辉光雹: 微棱鼓
                mpos *= float3(sx[hv], sy[hv], sz[hv]);
                bump = perlin3D(mpos*2.8+float3(seed*0.01,seed*0.01,seed*0.01))*(0.02+0.18*irreg);
                mpos += mnor * bump;
            } else {
                // 陨石: 4种陨石观感必须完全不同, 形状轮廓本质分化 —
                //   6陨铁=八面体化棱面钻石轮廓(L1球吸附+强沟壑) / 7熔岩核=球体+下方熔融滴垂
                //   8幽蓝星尘=光滑柔球(近零bump) / 9金焰焰星=泪滴彗头(尾侧锥形拉长)
                float bump;
                if(hv==6){
                    bump = perlin3D(mpos*4.5+float3(seed*0.03,seed*0.03,seed*0.03))*(0.05+0.30*irreg)
                         - abs(perlin3D(mpos*8.0+float3(uTime*0.2,uTime*0.2,uTime*0.2))) * 0.06 * irreg;
                    mpos += mnor * bump;
                    // 八面体化: 球面顶点径→L1球面(八面体) 62%吸附 = 棱面铁陨石轮廓
                    float3 nrm6 = normalize(mpos);
                    float l1 = abs(nrm6.x) + abs(nrm6.y) + abs(nrm6.z);
                    mpos *= lerp(1.0, 1.25/max(l1, 0.4), 0.62);
                    mpos.xz *= float2(1.10, 0.94);            // 微扁 (铁陨石常见扁棱块)
                } else if(hv==7){
                    bump = perlin3D(mpos*3.6+float3(seed*0.02,seed*0.02,seed*0.02))*(0.03+0.20*irreg);
                    mpos += mnor * bump;
                    mpos *= 1.35;                            // 沉缓巨石
                    // 熔融滴垂: 下方(-Y)顶点向下外拉伸 (重力熔融垂泪)
                    float drip7 = clamp(-normalize(mpos).y, 0.0, 1.0);
                    mpos *= 1.0 + 0.22 * drip7*drip7 * (0.7 + 0.3*sin(uTime*2.0+seed*0.01));
                    mpos.y -= drip7*drip7 * 0.28;
                } else if(hv==8){
                    bump = perlin3D(mpos*5.0+float3(seed*0.05,seed*0.05,seed*0.05)) * 0.012;  // 近光滑柔球
                    mpos += mnor * bump;
                    mpos *= 0.78;                            // 疾速小陨
                    mpos *= 1.0 + 0.03*sin(uTime*3.3+seed*0.013);       // 幽光呼吸
                } else {
                    bump = perlin3D(mpos*4.0+float3(seed*0.03,seed*0.03,seed*0.03))*(0.02+0.12*irreg);
                    mpos += mnor * bump;
                    // 泪滴彗头: 头(-Z)圆钝, 尾(+Z)锥形拉长 (弹道方向彗星轮廓;
                    // emit侧hv9姿态已对齐速度方向 → mesh -Z即飞行朝前)
                    float ln9 = max(length(mpos), 1e-3);
                    float t9 = clamp(mpos.z / ln9, -1.0, 1.0);
                    float cone = (t9 > 0.0) ? (1.0 - 0.52*t9*t9) : (1.0 + 0.12*t9*t9);
                    mpos.x *= cone; mpos.y *= cone;
                    mpos.z *= (t9 > 0.0) ? 1.95 : 1.05;
                }
                // 灼热脉动微缩放 (自发光陨石呼吸感)
                mpos *= 1.0 + 0.012*sin(uTime*7.0+seed*0.01);
            }
            float squash = clamp(shapeParam*0.25, 0.0, 0.45);
            mpos.y *= (1.0 - squash*0.5);
            mpos.xz *= (1.0 + squash*0.3);
            mnor = normalize(mnor);
        }

        if(type==6u){
            // 静止位姿分鳍(缩放/行波之前). 现行fish2只剩utag0尾与utag4其余,
            // 背鳍=脊柱上方薄片, 胸鳍=体侧外伸, 臀鳍=腹下薄片.
            if(meshInfo[ti].w == 0){
                if(muv.x < 1.0)
                    vFishFin = 1.0;
                else if(abs(mpos.x) > 0.040 && mpos.z > -0.16 && mpos.z < -0.05)
                    vFishFin = 1.0;
                else if(mpos.y > 0.050 && mpos.z > -0.06 && mpos.z < 0.08)
                    vFishFin = 1.0;
                else if(mpos.y < -0.072 && mpos.z > -0.12 && mpos.z < 0.10)
                    vFishFin = 1.0;
            }
            // 内置鱼群: 单chunk霓虹脂鲤mesh. 摆尾/胸鳍/弯曲按体轴几何做, 不按UV分区.
            // 渲染系: 头=-Z, X=左右, Y=背腹
            // 全物种共享单chunk基础mesh(fish_mesh_data.h, 原小鱼群素材提取),
            //        物种体型差异=程序化皮肤+kFishScale非均匀缩放(缩放/拉长/加宽/压扁)
            int fsv = clamp((int)texIdxF-62, 0, 9);   // int索引(下方数组下标必须整型)
            // --- 物种体型morph: kFishScale=(sx,sy,sz) per渲染物种 ---
            // 0小鱼(1.05,1.00,1.65)=大鱼同长宽比(瘦长化;
            // fullLenF自动补偿渲染全长不变=小鱼仍为基准尺寸1)
            // / 1大鱼(1.05,1.00,1.65) / 2,3锦鲤(1.45,1.15,1.42)放大加宽
            // / 4鲑鱼(0.92,1.05,1.85)放大拉长; 5-9=对应鱼群槽位(dup, 旧存档兼容)
            // morph仅对**内置单chunk基础mesh**(meshInfo.w==0)生效 —
            // 该表为内置鱼的体型标定; uvRaw外部mesh(fbx原生几何, fitLength
            // 归一化自持真实比例, 如鱼缸36物种)再叠内置物种非均匀缩放=语义错误
            // (fsvS按texIdx钳9恒取鲑鱼(0.92,1.05,1.85)→净×1.85体长拉伸)。
            // 尺寸链: uvRaw跳过morph后mesh全长=fitLength原值(0.432), 下方
            // sizeMul=(spScale×1.75)/fullLenF(满长表0.799=0.432×1.85) ⇒
            // 有效系数=0.432×spScale×1.75(与外部素材sizeK标定分母一致, 分辨率
            // 无关厘米比例直达成; 示例鲑鱼=0.432×4.00×1.75=3.024)
            static const float3 kFishScale[10]={
                float3(1.05,1.00,1.65), float3(1.05,1.00,1.65), float3(1.45,1.15,1.42),
                float3(1.45,1.15,1.42), float3(0.92,1.05,1.85),
                float3(1.05,1.00,1.65), float3(1.05,1.00,1.65), float3(1.45,1.15,1.42),
                float3(0.92,1.05,1.85), float3(0.92,1.05,1.85)};
            if(meshInfo[ti].w == 0){
                // 在此快照未缩放绑定空间位置(kFishScale/变形/roll/世界朝向前)
                // — FS 3D眼绘制用(眼点实测坐标=本空间)
                vMeshPos = mpos;
                float3 fs3 = kFishScale[fsv];
                mpos *= fs3;
                mnor = normalize(float3(mnor.x/fs3.x, mnor.y/fs3.y, mnor.z/fs3.z));
            }
            float phaseF = frac(seed * 0.013) * 6.2832;
            static const float swimHzTab[10]={3.0,1.8,1.4,1.4,2.0, 3.2,2.2,1.5,2.2,2.0};
            float swimHz = swimHzTab[fsv];
            {
                // 锁定变体: 面板 vfxA=尾摆频率Hz override (与昆虫/鸟同门控 extraParams.z>0.5)
                int emIdFs = (int)pdF(base+21);
                if(emIdFs >= 0 && emIdFs < uEmitterWindCount){
                    if(emitters[emIdFs].extraParams.z > 0.5)
                        swimHz = emitters[emIdFs].velParams.w;
                }
            }
            bool glideFish = (swimHz < 0.02);       // 0=定帧展示外形(auto-test用)
            // 相位=CS swimPhase积分; beatE=速比×转弯/逃离/掉头(rotation.y)
            float swimPhase = pdF(base+23);
            float beatE = clamp(pdF(base+9), 0.0, 1.9);
            pitch = 0.0;   // base+9已是beatE, 通用pitch必须清零
            // 体轴动画: 内置霓虹脂鲤与鱼缸uvRaw共用. uvRaw已归一化到全长0.432, 不叠kFishScale.
            {
                bool rawFish = (meshInfo[ti].w != 0);
                float3 fsA = rawFish ? float3(1.0,1.0,1.0) : kFishScale[fsv];
                float sx = fsA.x, sy = fsA.y, sz = fsA.z;
                // soft 0.90, 标定sway 0.85. 内置面板vfxB默认0.60; 鱼缸用发射器vfxB(1=标定).
                float softV = 0.90;
                // 胸鳍摆动幅度×2 — 1.2→2.4
                float pectAmpV = lerp(0.26, 0.55, softV) * 2.4;
                float effSwayV = min(clamp(uTypeVfx[6].y, 0.0, 1.5) * (0.85 / 0.60), 1.50);
                if(rawFish){
                    effSwayV = 0.85;
                    int emSw = (int)pdF(base+21);
                    if(emSw >= 0 && emSw < uEmitterWindCount)
                        effSwayV = clamp(emitters[emSw].velParams.y, 0.0, 1.5) * 0.85;
                }
                // 所有鱼摆尾幅度减半 — 标定层×0.5(内置/鱼缸全鱼;
                // 不动vfxB「尾摆幅度」参数默认值与滑条语义, ampFrac/dAmpT同步=法线一致)
                effSwayV *= 0.5;
                // 悬停微摆 / 巡航 / 冲刺急转(beatE→1.9)满档
                float envT = lerp(0.16, 0.81, smoothstep(0.12, 1.25, beatE))
                           * (1.0 + smoothstep(1.05, 1.90, beatE));
                float ph0T = swimPhase + phaseF;
                // 体轴: 吻端zLo → 尾尖zHi. 系数是未缩放mesh, 乘物种缩放
                float zLo = -0.216 * sz;
                float zHi =  0.216 * sz;
                float zSp = max(zHi - zLo, 0.01);
                float pedZ = 0.118358 * sz;   // 尾鳍前缘, 与身体同一条行波
                if(!glideFish){
                    float tT = clamp((mpos.z - zLo) / zSp, 0.0, 1.0);
                    float3 opos = mpos;
                    float pedT = clamp((pedZ - zLo) / zSp, 0.0, 1.0);
                    float tGn = max(0.0, (tT - pedT) / max(1.0 - pedT, 1e-3));
                    // 屏上体长 Lpx=size*spScale*1.75*screenScale (size=10@1080:
                    // 小鱼≈18px 大鱼≈53px 鲑≈70px 锦鲤≈88px).
                    // 摆动集中在尾段: 巡航尾尖半幅0.18L, 体中约0.04L
                    float burstW = smoothstep(1.05, 1.70, beatE);
                    float ampPowV = lerp(2.40, 1.90, burstW);
                    float effort = lerp(0.35, 1.0, smoothstep(0.15, 0.85, beatE));
                    float aHead = 0.008;
                    float aTail = lerp(0.18, 0.26, burstW);
                    float ampFrac = (aHead + (aTail - aHead) * pow(max(tT, 1e-4), ampPowV))
                                  * effort * (effSwayV / 0.85);
                    float ampT = ampFrac * zSp;
                    float kWaveV = lerp(3.20, 3.80, burstW);
                    float phT = ph0T - tT * kWaveV - softV * tGn * 0.65;
                    mpos.x += sin(phT) * ampT;
                    mpos.z -= (0.025 / (sz * sz)) * (ampT * kWaveV) * (ampT * kWaveV)
                            * max(mpos.z - zLo, 0.0);
                    // 行波弯曲法线同步(小变形线性): 位移场u=(dx(z),0,·) →
                    // n'=(nx,ny,nz−nx·dx/dz)。弯曲使真实表面法线随波斜率偏转
                    // (尾段±35°), 直体法线令FS背面剔除误判=弯曲侧身体三角形
                    // 穿模消失(弯曲越大越明显)。mnorTrue快照与转弯弯曲/heading/
                    // camPitch旋转链自动继承 — 内置鱼+鱼缸(uvRaw)同路径全覆盖
                    float dPhT = -(kWaveV + softV * 0.65
                                  * ((tT > pedT) ? 1.0 / max(1.0 - pedT, 1e-3) : 0.0)) / zSp;
                    float dAmpT = (aTail - aHead) * ampPowV
                                * pow(max(tT, 1e-4), max(ampPowV - 1.0, 0.0))
                                * effort * (effSwayV / 0.85);
                    float dxdzT = cos(phT) * dPhT * ampT + sin(phT) * dAmpT;
                    mnor = normalize(float3(mnor.x, mnor.y, mnor.z - mnor.x * dxdzT));
                    // 胸鳍: 体侧外伸的低位鳍, 绕鳍根拍. 窗用变形前坐标.
                    // 窗口系数=内置霓虹脂鲤单chunk mesh标定, 仅对
                    // meshInfo.w==0生效 — 鱼缸uvRaw(36物种fbx)鳍几何千差万别
                    // (pectZ跨[-0.151,+0.002]/pectX0.043~0.144/鳍y中心-0.05~0),
                    // 硬编码窗大量脱靶=胸鳍摆动失效; uvRaw的per物种窗口拍动由
                    // fish.lua注入vs_type_deform承载(tankAnim aP1=活体AABB标定)。
                    if(meshInfo[ti].w == 0){
                    float pectZ0 = -0.130 * sz;
                    float pectZ1 = -0.078 * sz;
                    float bodyHW = 0.036 * sx;
                    float pectX = 0.0973 * sx;
                    float rootT = min(bodyHW * 1.05 + 0.004 * sx, 0.80 * pectX);
                    float zwT = smoothstep(pectZ0 - 0.009 * sz, pectZ0 + 0.009 * sz, opos.z)
                              * (1.0 - smoothstep(pectZ1 - 0.009 * sz, pectZ1 + 0.009 * sz, opos.z));
                    float xwT = smoothstep(rootT, rootT + 0.06 * pectX, abs(opos.x));
                    float ywT = 1.0 - smoothstep(-0.030 * sy, -0.018 * sy, opos.y);
                    float finW = zwT * xwT * ywT;
                    if(finW > 0.001){
                        float sideT = (opos.x >= 0.0) ? 1.0 : -1.0;
                        float foldT = smoothstep(0.55, 1.45, beatE);   // 加速贴身
                        float flT = sin(ph0T * (5.0 / 4.2) + ((sideT > 0.0) ? 0.0 : 3.14159));
                        float ampPT = pectAmpV * (0.34 + 0.46 * envT) * lerp(1.0, 0.22, foldT);
                        float aR = flT * ampPT;
                        float cxC = sideT * rootT;
                        float cyC = -0.050 * sy;
                        float czC = (pectZ0 + pectZ1) * 0.5;
                        // 绕Y前后划(俯视可见) + 绕Z上下拍(侧视可见)
                        float cY = cos(aR), sY = sin(aR);
                        float dx = mpos.x - cxC;
                        float dz = mpos.z - czC;
                        float x1 = cY * dx + sY * dz;
                        float z1 = -sY * dx + cY * dz;
                        float aZ = aR * 0.55;
                        float cZ = cos(aZ), sZ = sin(aZ);
                        float py2 = mpos.y - cyC;
                        float x2 = cZ * x1 - sZ * py2;
                        float y2 = sZ * x1 + cZ * py2;
                        float foldK = 1.0 - 0.55 * foldT;
                        mpos.x = lerp(mpos.x, cxC + x2 * foldK, finW);
                        mpos.y = lerp(mpos.y, y2 + cyC, finW);
                        mpos.z = lerp(mpos.z, z1 + czC, finW);
                        // 胸鳍拍动法线同步(绕Y aR后绕Z aZ, 按finW混合) — 旋转±25°
                        // 不改法线=特定角度(垂直屏幕)剔除误判=鳍面缺色穿模
                        float pnx1 = cY * mnor.x + sY * mnor.z;
                        float pnz1 = -sY * mnor.x + cY * mnor.z;
                        float pnx2 = cZ * pnx1 - sZ * mnor.y;
                        float pny2 = sZ * pnx1 + cZ * mnor.y;
                        float3 pnP = lerp(mnor, float3(pnx2, pny2, pnz1), finW);
                        mnor = normalize(pnP);
                    }
                    // 霓虹脂鲤腹鳍=
                    // 腹下成对突起(mesh实测 z∈[-0.048,-0.006], 悬垂y<-0.088低于
                    // 腹底≈-0.080, |x|≤0.021, 前于臀鳍z≈+0.036)。窗=⑥b长腹丝同款
                    // 四重窗(z窗×x窗内缘渐入×腹线门=体顶点恒静止); 旋转与上方胸鳍
                    // 同构(绕Y前后划+绕Z×0.55上下拍+fold+法线同步), 0.5×幅度。
                    {
                        float zwP3 = smoothstep(-0.054 * sz, -0.045 * sz, opos.z)
                                   * (1.0 - smoothstep(-0.009 * sz, -0.003 * sz,
                                                       opos.z));
                        float xwP3 = smoothstep(0.021 * sx * 0.25,
                                                0.021 * sx * 0.55, abs(opos.x))
                                   * (1.0 - smoothstep(0.021 * sx * 1.02,
                                                       0.021 * sx * 1.02 + 0.005,
                                                       abs(opos.x)));
                        float outP3 = smoothstep(-0.076 * sy, -0.092 * sy, opos.y);
                        float finP3 = zwP3 * xwP3 * outP3;
                        if(finP3 > 0.001){
                            float sideP3 = (opos.x >= 0.0) ? 1.0 : -1.0;
                            float foldP3 = smoothstep(0.55, 1.45, beatE);
                            float flP3 = sin(ph0T * (5.0 / 4.2)
                                             + ((sideP3 > 0.0) ? 0.0 : 3.14159));
                            float ampP3 = pectAmpV * 0.5 * (0.34 + 0.46 * envT)
                                        * lerp(1.0, 0.22, foldP3);
                            float aR3 = flP3 * ampP3;
                            float cxC3 = sideP3 * 0.021 * sx * 0.4;  // 鳍根中外缘
                            float cyC3 = -0.080 * sy;                // 鳍根高度=腹缘
                            float czC3 = -0.026 * sz;                // 鳍z中心
                            float cY3 = cos(aR3), sY3 = sin(aR3);
                            float dx3 = mpos.x - cxC3;
                            float dz3 = mpos.z - czC3;
                            float x1_3 = cY3 * dx3 + sY3 * dz3;
                            float z1_3 = -sY3 * dx3 + cY3 * dz3;
                            float aZ3 = aR3 * 0.55;
                            float cZ3 = cos(aZ3), sZ3 = sin(aZ3);
                            float py3 = mpos.y - cyC3;
                            float x2_3 = cZ3 * x1_3 - sZ3 * py3;
                            float y2_3 = sZ3 * x1_3 + cZ3 * py3;
                            float foldK3 = 1.0 - 0.55 * foldP3;
                            mpos.x = lerp(mpos.x, cxC3 + x2_3 * foldK3, finP3);
                            mpos.y = lerp(mpos.y, y2_3 + cyC3, finP3);
                            mpos.z = lerp(mpos.z, z1_3 + czC3, finP3);
                            // 法线同步(绕Y后绕Z按finP3混合; mnorTrue下方整体继承)
                            float pnx1_3 = cY3 * mnor.x + sY3 * mnor.z;
                            float pnz1_3 = -sY3 * mnor.x + cY3 * mnor.z;
                            float pnx2_3 = cZ3 * pnx1_3 - sZ3 * mnor.y;
                            float pny2_3 = sZ3 * pnx1_3 + cZ3 * mnor.y;
                            mnor = normalize(lerp(mnor, float3(pnx2_3, pny2_3, pnz1_3),
                                                 finP3));
                        }
                    }
                    }   // pect gate end (built-in mesh only)
                }
                mnorTrue = mnor;
                // 转弯弯曲: roll=CS写入的体轴弧角(κ×体长, 钳±0.95), 头端不动
                // 尾端扫出弧线; 消费后清零(下方通用Rz不再叠加)
                float bendA = clamp(roll, -1.0, 1.0);
                roll = 0.0;
                if(abs(bendA) > 0.005){
                    float tBn = clamp((mpos.z - zLo) / zSp, 0.0, 1.0);
                    float thB = bendA * pow(max(tBn, 0.0), 1.35);
                    float cB = cos(thB), sB = sin(thB);
                    float dzB = mpos.z - zLo;
                    float xB0 = mpos.x;              // 弯曲前局部x(精确法线项用)
                    float nxB = cB * mpos.x + sB * dzB;
                    float nzB = -sB * mpos.x + cB * dzB;
                    mpos.x = nxB;
                    mpos.z = nzB + zLo;
                    // 圆弧弯曲精确法线: n' = Ry(thB)·n + thB'(z)·G, G=(−sB·x−cB·dz,
                    // 0, sB·x−cB·dz)(x,dz=弯曲前局部坐标) — ∂P/∂z切向含旋转角梯度
                    // thB'项, 纯Ry(thB)旋转漏掉它: 大弯曲(0.95)垂直屏幕时flank法线
                    // z偏差达±0.6主导剔除判定=误剔穿模
                    float dBdz = bendA * 1.35 * pow(max(tBn, 1e-4), 0.35) / zSp;
                    float gxB = -sB * xB0 - cB * dzB;
                    float gzB =  sB * xB0 - cB * dzB;
                    float nNx = cB * mnor.x + sB * mnor.z + dBdz * gxB;
                    float nNz = -sB * mnor.x + cB * mnor.z + dBdz * gzB;
                    float nNL = rsqrt(nNx*nNx + mnor.y*mnor.y + nNz*nNz);
                    mnor = float3(nNx*nNL, mnor.y*nNL, nNz*nNL);
                    float nTx = cB * mnorTrue.x + sB * mnorTrue.z + dBdz * gxB;
                    float nTz = -sB * mnorTrue.x + cB * mnorTrue.z + dBdz * gzB;
                    float nTL = rsqrt(nTx*nTx + mnorTrue.y*mnorTrue.y + nTz*nTz);
                    mnorTrue = float3(nTx*nTL, mnorTrue.y*nTL, nTz*nTL);
                }
            }
        }

        if(type==5u){
            // === 飞鸟: 柔性扇翅 + per-species体型变形 ===
            // 鸟mesh UV分区: [0,1)翅内段 [1,2)翅外段 [2,3)尾 [3,4)头颈 [4,5)身体
            // 单对大翅(mesh 6列细分): 扇动角沿utag从翅根→翅尖渐变(相位滞后)=柔性鞭动
            float utag = muv.x;
            int bsv = clamp((int)texIdxF - 52, 0, 9); // 鸟种 (TEX_FLY_BASE=52)
            float phaseB = frac(seed * 0.013) * 6.2832;
            // 扇翅频率: 随机用鸟种表; 锁定变体用面板 vfxA (0=滑翔)
            float flapHzB = (bsv==0||bsv==6) ? 8.0 : (bsv==1) ? 5.0 : (bsv==2) ? 1.5
                          : (bsv==3||bsv==7) ? 2.0 : (bsv==4) ? 2.0 : (bsv==5) ? 6.0
                          : (bsv==8) ? 3.6 : 3.0;
            {
                int emIdB = (int)pdF(base+21);
                if(emIdB >= 0 && emIdB < uEmitterWindCount){
                    if(emitters[emIdB].extraParams.z > 0.5)
                        flapHzB = emitters[emIdB].velParams.w;
                }
            }
            float wingFreqB = max(flapHzB, 0.0) * 6.2831853;
            // vfxA=0: 滑翔展翅, 不强制扇 (特写/auto-test 用来验外形)
            bool glideB = (flapHzB < 0.02);
            // 不对称拍翅: 下扇(power stroke)快而有力, 上扇(recovery)慢而柔
            float phRaw = uTime * wingFreqB + phaseB;
            float phMod = glMod(phRaw, 6.2831853);
            float flap01B;
            if(phMod < 3.14159) flap01B = phMod / 3.14159;              // 下扇: 线性(快)
            else flap01B = 1.0 - smoothstep(0.0, 1.0, (phMod - 3.14159) / 3.14159); // 上扇: 缓收
            // 体型在 generateBirdMesh(bsv): 禁止再统一缩放把10种捏成同一具香肠

            // === 柔性扇翅: 沿翅展角度渐变 (翅根→关节→翅尖) ===
            // 真实鸟类: 翅根先动, 翅尖滞后跟随 — 柔性鞭动, 非刚体旋转
            if(!glideB && utag < 2.0){
                // wingT: 0=翅根 1=翅尖 (utag∈[0,2)映射: 内段[0,1)→[0,0.5), 外段[1,2)→[0.5,1))
                float wingT = clamp(utag * 0.5, 0.0, 1.0);
                // per-species 扇角: 鹰小幅度慢拍, 雀高频小摆, 鹤优雅大慢拍
                float flapRangeB, flapMinB;
                if(bsv==2){ flapRangeB=0.55; flapMinB=-0.22; }       // 鹰: 小幅
                else if(bsv==4){ flapRangeB=1.10; flapMinB=-0.35; }  // 鹤: 大幅慢拍
                else if(bsv==1){ flapRangeB=1.30; flapMinB=-0.40; }  // 燕: 大幅快拍
                else if(bsv==3||bsv==7){ flapRangeB=0.85; flapMinB=-0.30; } // 雁
                else if(bsv==8){ flapRangeB=0.90; flapMinB=-0.28; }  // 海鸥
                else { flapRangeB=1.00; flapMinB=-0.32; }            // 雀/鸽/火烈鸟
                // === 柔性: 相位滞后+幅度增益沿翅展分布 ===
                // 翅尖滞后0.10周期(~36°), 幅度×1.10(轻微甩动)
                float lagT = wingT * 0.10;                            // 相位滞后(周期比)
                float phLag = phRaw - lagT * 6.2831853;
                float phLagMod = glMod(phLag, 6.2831853);
                float flap01Lag;
                if(phLagMod < 3.14159) flap01Lag = phLagMod / 3.14159;
                else flap01Lag = 1.0 - smoothstep(0.0, 1.0, (phLagMod - 3.14159) / 3.14159);
                float ampGain = 1.0 + wingT * 0.10;                   // 翅尖幅度增益(轻)
                // 角度插值: 翅根角(滞后小)→翅尖角(滞后大+增益)
                float angRoot = flap01B * flapRangeB + flapMinB;
                float angTip  = flap01Lag * flapRangeB * ampGain + flapMinB;
                float angB = lerp(angRoot, angTip, wingT);
                // 前缘俯仰扭转: 轻微攻角变化
                float twistB = sin(phLag) * 0.10 * wingT;
                bool isLeftB = (mpos.x < 0.0);
                if(isLeftB){ angB = -angB; twistB = -twistB; }
                // 绕Z轴拍动(位置)
                float caB = cos(angB), saB = sin(angB);
                float pxB = mpos.x;
                mpos.x = caB * pxB - saB * mpos.y;
                mpos.y = saB * pxB + caB * mpos.y;
                // 绕X轴扭转(前缘攻角) — Y/Z分量旋转
                float ctB = cos(twistB), stB = sin(twistB);
                float pyT = mpos.y, pzT = mpos.z;
                mpos.y = ctB * pyT - stB * pzT;
                mpos.z = stB * pyT + ctB * pzT;
                float nxB = mnor.x, nyB = mnor.y;
                mnor.x = nxB * caB - nyB * saB;
                mnor.y = nxB * saB + nyB * caB;
                mnor = normalize(mnor);
            } else if(utag < 3.0){
                // 尾羽: 微微随扇翅俯仰 (反相小摆). 叉尾/扇尾已在mesh里, 禁止再拉Z
                if(!glideB){
                    float tailAng = sin(phRaw + 3.14159) * 0.06;
                    float caT = cos(tailAng), saT = sin(tailAng);
                    float pz = mpos.z, py = mpos.y;
                    mpos.z = caT * pz + saT * py;
                    mpos.y = -saT * pz + caT * py;
                }
            } else if(!glideB){
                // 身体/头: 扇翅反作用颠簸 (下扇时微升, 用flap01B峰值)
                mpos.y += flap01B * 0.05;
            }

            // 颈/躯干/头/喙/脚: 圆柱径向法线 (低模棱面黑纹根治) —
            // 细长颈每棱仅2面, 面积加权平滑后法线仍锐利, 特定光向下呈黑色
            // 锯齿棱线(麻雀对照实验证实: 短粗颈无纹/细长颈有纹=纯几何光照效应)。
            // 以脊柱z轴为轴把法线80%投影为径向+20%保留原法线, 光照连续圆柱化。
            if(utag >= 3.0){
                float2 radialB = float2(mpos.x, mpos.y + 0.095);
                float rlB = length(radialB);
                if(rlB > 1e-4){
                    mnor = normalize(float3(radialB.x / rlB, radialB.y / rlB, 0.0) * 0.8 + mnor * 0.2);
                }
            }
        }

        if(type==16u){
            // === 昆虫翅膀扇动 — 大幅3D运动+强扭转+强身体颠簸 ===
            float utag = muv.x;
            int isv = clamp((int)texIdxF - 148, 0, 9);
            float phase = frac(seed * 0.013) * 6.2832;
            // wingFreq = 每秒振动次数(Hz), 乘2π转为角频率
            // per-emitter (emVfx.x) — 多昆虫发射器各自翅膀频率, 不再互串
            float wingFreq = max(emVfx.x, 0.01) * 6.2831853;
            // 非对称beat: 下扇猛烈(power stroke), 上扇优雅(recovery)
            float sinPhase = sin(uTime * wingFreq + phase);
            // 统一线性映射: sinPhase∈[-1,1] → flap01∈[0,1], 保证连续无停顿
            float flap01 = sinPhase * 0.5 + 0.5;
            // 身体颠簸: 仅蝶类(0-3,8,9)大幅颠簸, 其他物种不颠簸
            if(utag >= 2.25){
                float bobAmp;
                if(isv <= 3 || isv >= 8) bobAmp = 0.10;  // 蝶类/炫彩蝶/小精灵: 大幅颠簸
                else bobAmp = 0.0;  // 蜜蜂/甲虫/蜻蜓/豆娘: 不颠簸
                // 下扇时身体被推升 (用abs(sin)同步正向力)
                float beatForce = max(0.0, sin(uTime * wingFreq + phase));
                mpos.y += beatForce * bobAmp;
                mpos.y -= (1.0 - beatForce) * bobAmp * 0.3; // 上扇时微下沉
                // 横向摇摆 (蝶类特有 — 随beat左右晃)
                if(isv <= 3 || isv >= 8)
                    mpos.x += sin(uTime * wingFreq * 0.5 + phase + 1.5) * bobAmp * 0.5;
            }
            if(utag < 2.25){
                bool isHind = (utag >= 1.0);
                bool isLeft = (mpos.x < 0.0);
                // 扇翅角度范围 — 从水平下方到竖直上方
                // flap01=0 → 翅膀略低于水平(下扇终点), flap01=1 → 翅膀竖直(上扇终点)
                // 映射: ang = flap01 * range + minAng
                float flapRange, flapMin;
                if(isv == 5){
                    // 甲虫: 前翅(鞘翅)完全不振动(ang=0); 后翅(翅膜)以展平为基准小幅振动
                    if(!isHind){
                        flapRange = 0.0f; flapMin = 0.0f;  // 鞘翅: 静止覆盖背部
                    } else {
                        flapRange = 0.70f; flapMin = -0.20f;  // 翅膜: 展平基准±20°
                    }
                } else if(isv == 4){
                    flapRange = 0.50f; flapMin = -0.24f;  // 蜜蜂: 展平状态振动 (~-14°~+14°)
                } else if(isv == 6){
                    // 蜻蜓: 展平基准振动, 振幅中等(前后翅反相)
                    flapRange = 1.00f; flapMin = -0.30f;  // 展平±30°
                } else if(isv == 7){
                    // 豆娘: 展平基准振动, 振幅较小
                    flapRange = 0.70f; flapMin = -0.20f;  // 展平±20°
                } else if(isv == 8){
                    if(uInsectDisplayMode > 0.5){
                        // 单粒子展示模式: 翅膀固定在近水平展开 (展示翅面渲染效果)
                        flapRange = 0.34f; flapMin = -0.07f;
                        flap01 = 0.28 + sin(uTime * 2.0 + phase) * 0.06;
                    } else {
                        // 正式飞行: 大幅扇翅 (振幅加倍)
                        flapRange = 3.0f; flapMin = -0.50f;
                    }
                } else {
                    flapRange = 3.0f; flapMin = -0.50f;  // 蝶类: 大幅扇翅 (振幅加倍)
                }
                // 蜻蜓/豆娘后翅: 与前翅反相振动(更真实的飞行姿态)
                if((isv == 6 || isv == 7) && isHind){
                    flap01 = sin(sinPhase + 3.14159) * 0.5 + 0.5;
                }
                // 映射flap01到角度: 水平下方→竖直上方
                // 原理: flap01∈[0,1]线性映射到[flapMin, flapMin+flapRange]弧度范围
                float ang = flap01 * flapRange + flapMin;
                if(isHind && isv != 6 && isv != 7) ang *= 0.82; // 后翅幅度为前翅82%(空气动力学耦合)
                if(isLeft) ang = -ang;                           // 左翅反向(对称扇动)
                // === 3D翅膀运动: 绕Z轴旋转(身体纵轴) + 沿翅长轴扭转 ===
                // 需求来源: 翅膀扇动动画 — 翅尖上下运动+扭转
                // 数据来源: ang(扇动角度), mpos(Mesh空间顶点, 已Y↔Z交换), muv(UV)
                // 原理: 新坐标系 — X=翅长(左右), Y=翅法线(上下), Z=身体纵轴(前后)
                //       翅膀在XZ平面展开, 法线=(0,1,0)
                //       绕Z轴(身体轴)旋转ang: X→Y方向位移, 翅尖(x最大)Y方向位移最大 → 上下扇动
                // 正确性: 绕Z轴旋转矩阵 RZ(ang)作用于:
                //         x'=cos*x-sin*y, y'=sin*x+cos*y (z不变)
                //         翅膀初始y=0 → x'=cos*x, y'=sin*x (y'>0=翅尖抬起, <0=下压)
                float wingU_val = frac(utag);
                float wingDist = wingU_val;  // 0=翅根, 1=翅尖
                float ca = cos(ang), sa = sin(ang);
                float px = mpos.x;
                // 基础旋转: 绕Z轴 — X→Y (翅膀上下拍动)
                mpos.x = ca * px - sa * mpos.y;  // x' = cos*x - sin*y (y初始=0 → cos*x)
                mpos.y = sa * px + ca * mpos.y;  // y' = sin*x + cos*y → 翅尖(x大)上下扇动
                // mpos.z不变(翅宽方向=身体前后, 不参与扇动)
                // 翅膀平坦: 无扭转(twist) — 扭转会造成翅尖弯曲
                // 法线同步旋转 — 绕Z轴(与位置相同的旋转矩阵)
                // 数据来源: mnor(Mesh空间法线, 翅膀初始=(0,1,0))
                // 原理: 绕Z轴旋转: N'=(Nx*cos-Ny*sin, Nx*sin+Ny*cos, Nz)
                // 正确性: 初始法线(0,1,0) → (-sin(ang), cos(ang), 0)
                //         法线随扇动从正Y(背部朝天)倾斜 → 光照随扇动变化 ✓
                float norX_old = mnor.x, norY_old = mnor.y;
                mnor.x = norX_old * ca - norY_old * sa;
                mnor.y = norX_old * sa + norY_old * ca;
                mnor = normalize(mnor);
                // Z-sort纯靠mesh顶点顺序(后翅先画,前翅后画), VS不做z偏移
            }
        }

        // ===== 体积粒子: 单位盒仅作 raymarch 包围盒, 外观完全由物理驱动密度场 =====
        float splashW = pdF(base+23);
        float3 pVel = float3(pdF(base+4),pdF(base+5),pdF(base+6));
        float impactStr = shapeParam;
        float2 impactDir = float2(pdF(base+12), pdF(base+15)); // pitchVel, yawVel 复用为撞击方向
        float volExtX = 1.0; // 保存云雾ext.x供VS size补偿
        // ===== Lua 注入钩子 — 通用 per-type 顶点形变入口 =====
        // 本体只放标记行: shader.set_inject("vs_type_deform", code) 注册的 HLSL
        // (Lua运行时提交) 整行替换此标记 → 重编译 → 每帧GPU执行。作用域可见:
        // type(uint) / mpos,mnor,mnorTrue,muv / fvidx(变体号) / seed,seedN /
        // pitch,roll(可修改, 下方通用旋转消费) / size / pVel / splashW /
        // varParams SSBO(type*64+variant*4: shape/fallA/fallB/user) / uTime。
        // ⚠ 本文件内注入标记字面(kInjectTag, 见 shader_manager.h)必须**唯一**且仅
        // 出现在本标记行 — 任何注释里出现该字面都会被优先命中 → 注入代码插到
        // main() 之外 → 局部变量全 undefined(C1503) → mesh program 编译失败
        // (静默保留旧 shader, 画面不变)。shader_manager.cpp 已加固为
        // "行首//+整行"严格判定并对形如标记的行告警, 但注释仍应避免出现该字面。
        // 编译失败由 reloadPrograms 兜底保留旧 program(画面不崩)。
        // @LUA_INJECT:vs_type_deform
        // 云雾/烟雾 per-emitter 风致平流drive/风向 —
        // 与物理CS同公式: drive=max(|emitter面板风|×风感度/12, 归一化外部风),
        // 外部风归一用 本emitter 的微风/声浪系数(emitters[emId].normalWind.zw),
        // 越界回退 per-type 表(uTypeNormalWind)。消除类型间互串
        vWindDrv = 0.0;
        vWindDir = float2(0.0,0.0);
        if(type==11u || type==12u){
            int emIdW = (int)pdF(base+21); // extra.y = emitter索引
            float wfLoc = uTypeWindFactor(min(type, 16u));
            float bScale = uTypeNormalWind[min(type,16u)].z;
            float aScale = uTypeNormalWind[min(type,16u)].w;
            float2 emWind2 = float2(0.0,0.0); // 无归属(越界): 面板风不可知 → 0(仅外部风路径)
            if(emIdW >= 0 && emIdW < uEmitterWindCount){
                wfLoc = emitters[emIdW].extraParams.y;          // per-emitter 风感度
                bScale = emitters[emIdW].normalWind.z;          // per-emitter 微风系数
                aScale = emitters[emIdW].normalWind.w;          // per-emitter 声浪系数
                emWind2 = emitters[emIdW].windEnv.xy;           // per-emitter 面板风
            }
            // 外部风归一 (与CS一致: /80000,/30000 + 力量级tanh线性近似)
            float bN = clamp(bScale / 80000.0, 0.0, 1.0) *
                       clamp(length(uEnvWindExt) * 10.0, 0.0, 1.0);
            float aN = clamp(aScale / 30000.0, 0.0, 1.0) *
                       clamp(length(uEnvWindExt) * 2.5, 0.0, 1.0);
            // 面板风drive倍率与物理CS一致 — 烟雾×5, 云雾×2
            // (低风更快达到可见平流; 封顶clamp 0~1保持上限不变)
            float mulLoc = (type==12u) ? 5.0 : 2.0;
            float drv = clamp(length(emWind2) * wfLoc * mulLoc / 12.0, 0.0, 1.0);
            vWindDrv = max(drv, max(bN, aN));
            float2 wSum = emWind2 + uEnvWindExt; // 面板风 + 外部风(微风+声浪)
            vWindDir = (dot(wSum, wSum) > 1e-10) ? normalize(wSum) : float2(0.0,0.0);
        }
        // 鱼群水下暗度 — 水面鱼(发射器锚点在水面范围)在水波下方渲染,
        // 按深度渐暗(水面0.30 → 深处0.75); 非水面鱼=0(不变暗)。
        // 复用vWindDrv槽位(t6不消费云雾平流drive, 互不冲突), FS vType==6分支读取
        if(type==6u && fishWaterF > 0.5){
            int emIdDk = (int)pdF(base+21);
            if(emIdDk >= 0 && emIdDk < uEmitterWindCount){
                float waterYDk = emitters[emIdDk].viewParams.z;          // 水面线y(发射器中心)
                float ryDk = max(abs(emitters[emIdDk].sizeDir.y), 60.0); // 水域半径
                float depthDk = clamp((waterYDk - pos.y) / max(ryDk * 1.1, 80.0), 0.0, 1.0);
                vWindDrv = lerp(0.30, 0.75, depthDk);
            }
        }
        if(type==7u||type==9u||type==10u||type==11u||type==12u||type==14u||type==15u){
            float3 ext = float3(1.0,1.0,1.0);
            float vlen = length(pVel.xy);
            float ageLoc = clamp(1.0 - vLifeRatio, 0.0, 1.0);
            if(type==7u && splashW < 0.5){
                // 雨丝: mesh 必须是宽松 AABB (禁止极细盒破坏 raymarch 归一化)
                // 细丝外形 100% 由 FS dens 决定
                float stretch = 1.55 + clamp(vlen/200.0, 0.0, 1.6);
                ext = float3(0.42, stretch, 0.42);
            } else if(type==7u && splashW < 1.5){
                // 雨落地水花: 与独立水花同 AABB
                float s = 1.15 + 0.35*ageLoc;
                ext = float3(s*1.45, s*1.35, s*0.75);
                pitch = 0.0; roll = 0.0;
            } else if(type==7u){
                // 雨落地水波: 与独立水波同 AABB
                float s = 1.25 + 0.55*ageLoc;
                ext = float3(s, 0.55 + 0.12*ageLoc, s);
                pitch = 0.0; roll = 0.0;
            } else if(type==14u){
                // 水花皇冠域: 更宽更高, 容纳冠环+飞沫
                float s = 1.15 + 0.35*ageLoc;
                ext = float3(s*1.45, s*1.35, s*0.75);
                pitch = 0.0; roll = 0.0;
            } else if(type==15u){
                // 独立水波: 扁盘但仍需厚度命中 raymarch (形状不变)
                float s = 1.25 + 0.55*ageLoc;
                ext = float3(s, 0.55 + 0.12*ageLoc, s);
                pitch = 0.0; roll = 0.0;
            } else if(type==9u){
                float lenMul = 0.85 + 0.50*clamp(uTypeVfx[9].x,0.0,1.5);
                float jagMul = 0.90 + 0.40*clamp(uTypeVfx[9].y,0.0,1.5);
                ext = float3(1.15*jagMul, 2.50*lenMul, 1.15*jagMul);
                pitch = 0.0; roll = 0.0;
            } else if(type==10u){
                // 按火焰种差改 AABB: 火炬瘦高 / 地火扁宽 / 喷射细长
                int fsv=clamp((int)texIdxF-102,0,9);
                float rise = clamp(max(pVel.y,0.0)/140.0, 0.0, 1.0);
                float fat=1.0, tall=1.15;
                if(fsv==0){ fat=1.45; tall=0.85; }
                else if(fsv==1){ fat=0.55; tall=1.70; }
                else if(fsv==2){ fat=1.00; tall=1.00; }
                else if(fsv==3){ fat=1.70; tall=1.15; }
                else if(fsv==4){ fat=0.75; tall=1.35; }
                else if(fsv==5){ fat=0.95; tall=1.05; }
                else if(fsv==6){ fat=0.80; tall=1.15; }
                else if(fsv==7){ fat=1.40; tall=0.70; }
                else if(fsv==8){ fat=0.40; tall=1.95; }
                else { fat=1.95; tall=0.55; }
                float turb = 0.08*clamp(uTypeVfx[10].y,0.0,1.5);
                ext = float3(fat*(1.0+0.12*ageLoc+turb), tall*(1.05+0.30*rise), fat*(1.0+0.12*ageLoc+turb));
                pitch = 0.0; roll = 0.0;
            } else if(type==11u || type==12u){
                // 云雾/烟雾分流包围盒: typeSteam(蒸汽/云雾)=扁盒横向铺展; typeSmoke(升腾烟)=竖直高盒烟柱
                int cloudSV = (int)clamp(texIdxF - ((type==11u) ? 112.0 : 122.0), 0.0, 9.0);
                if(type==12u){
                    // 升腾烟系: 方形bbox(XZ=Y等宽, 非竖直拉高); 宽窄按variant
                    // 3水蒸气(0-2) 3热雾(3-5) 4烟(6-9)
                    float smkFat = 1.0;
                    if(cloudSV==0)      smkFat = 1.10; // 沸腾水汽: 大团
                    else if(cloudSV==1) smkFat = 1.05; // 温泉水汽: 中大团
                    else if(cloudSV==2) smkFat = 0.72; // 蒸汽熨斗: 细束
                    else if(cloudSV==3) smkFat = 1.15; // 桑拿热雾: 宽团
                    else if(cloudSV==4) smkFat = 1.35; // 温泉热雾: 最宽薄展
                    else if(cloudSV==5) smkFat = 1.15; // 火山酸雾: 宽团
                    else if(cloudSV==6) smkFat = 0.66; // 炊烟袅袅: 细瘦
                    else if(cloudSV==7) smkFat = 1.10; // 浓密黑烟: 粗浓
                    else if(cloudSV==8) smkFat = 0.60; // 香炉青烟: 更细
                    else                smkFat = 0.44; // 蜡烛余烟: 最细
                    ext = float3(smkFat, 1.0, smkFat); // 方形bbox: X=Y=Z等比例(雾/烟横向铺展)
                } else {
                    // typeSteam(蒸汽/云雾): 扁盒(横向铺展)
                    if(cloudSV==5) ext = float3(1.60, 0.40, 1.60);   // 棉花白云: 宽厚比4:1
                    else if(cloudSV==4) ext = float3(2.00, 0.50, 2.00); // 水汽白云: 宽厚比4:1
                    else ext = float3(2.00, 0.50, 2.00);              // 蒸汽/雾气: 扁平, 宽厚比4:1
                }
                volExtX = ext.x;
                pitch = 0.0; roll = 0.0;
            } else {
                float squash = clamp(impactStr*0.12, 0.0, 0.25);
                ext = float3(0.85+squash, 0.85-squash*0.35, 0.85+squash);
            }
            // 先保存单位局部位 (供 FS raymarch 一致归一化), 再施 ext 到裁剪空间
            float3 localUnit = mpos;
            mpos *= ext;
            // 雨丝体积域对齐速度方向
            if(type==7u && splashW < 0.5){
                if(vlen > 1.0){
                    float2 dir = pVel.xy / vlen;
                    float ang = atan2(dir.x, -dir.y);
                    float ca=cos(ang), sa=sin(ang);
                    float3 p0 = mpos;
                    mpos = float3(ca*p0.x + sa*p0.y, -sa*p0.x + ca*p0.y, p0.z);
                    localUnit = float3(ca*localUnit.x + sa*localUnit.y, -sa*localUnit.x + ca*localUnit.y, localUnit.z);
                }
            }
            // FS 在稳定单位盒 [-1,1] raymarch; 投影仍用 ext 后的 mpos
            vLocalPos = localUnit * 2.0;
        }
    // === Roll/Pitch旋转 — 全类型通用 ===
    // 需求来源: 粒子姿态旋转 — 叶子翻滚, 花瓣飘旋, 昆虫banking
    // 数据来源: roll=p.rotation.x(绕Z轴=banking), pitch=p.rotation.y(绕X轴=俯仰)
    // 原理: 先做pitch(绕X轴), 再做roll(绕Z轴)
    //   昆虫: pitch和roll由CS计算为微弱banking值, 主要朝向由heading旋转处理
    float cr=cos(roll),sr=sin(roll),cp=cos(pitch),sp=sin(pitch);
    // mul(v,M)≡GL M·v 需 M=M_glᵀ(HLSL行主序的行=GLSL列主序的列) — 构造
    // 参数与GLSL逐字相同即正确; 曾误以为行主序需转置参数→双重转置=
    // Rx(−pitch)·Rz(−roll) 旋转反转(#2234: 注入倾角露底不露顶根因)
    float3x3 mx=float3x3(1,0,0, 0,cp,-sp, 0,sp,cp);  // Rx(pitch) ≡GLSL
    float3x3 mz=float3x3(cr,-sr,0, sr,cr,0, 0,0,1);  // Rz(roll) ≡GLSL
    float3 rp; float3 rn; float3 rtan; float3 rbit; float3 rnr;
    if(flakeBB){
        // billboard: 跳过3D roll/pitch(翻滚会让quad侧对镜头变斜线),
        // 改屏幕平面内自旋(Rz) — CS积分的roll速率即flake飘落打转, 恒面向相机。
        float caB=cos(roll),saB=sin(roll);
        rp=float3(caB*mpos.x-saB*mpos.y, saB*mpos.x+caB*mpos.y, mpos.z);
        rn=float3(0.0,0.0,1.0);
        rnr=rn;
        rtan=float3(caB,saB,0.0);
        rbit=float3(-saB,caB,0.0);
    } else {
        rp=mul(mul(mpos,mx),mz); rn=mul(mul(mnor,mx),mz); rnr=mul(mul(mnorTrue,mx),mz);  // GL: M*v (column-major)
        rtan = mul(mul(float3(1,0,0),mx),mz);  // GL: M*v (column-major)
        rbit = mul(mul(float3(0,1,0),mx),mz);  // GL: M*v (column-major)
    }
    // === 昆虫heading: 从速度方向计算身体朝向 ===
    // 蝶/蜂/甲虫身体朝向飞行方向+头部45°朝上; 蜻蜓/豆娘身体与xz平面平行
    //
    // Mesh坐标系(particle_mesh.cpp行1089-1100确认): 
    //   X=翅长(左右), Y=翅法线(上下/背), Z=身体纵轴
    //   头 = -Z (远方), 尾 = +Z (近处)
    //   (交换代码: old(x,y,z)→new(x,z,-y), old头=+Y→new z=-Y=-bodyLen→头=-Z)
    //
    // 目标: 将头(-Z)旋转到pVel(飞行速度方向)
    //
    // Step1 绕Y轴(yawH): 旋转XZ平面, 使头(-Z)对齐vel.xz水平投影方向
    //   Ry(θ): x'=x*cos+z*sin, z'=-x*sin+z*cos
    //   头(0,0,-1)经Ry(θ): x'=-sin(θ), z'=-cos(θ)
    //   要使(-sin(θ),-cos(θ))方向=normalize(fwd.x,fwd.z)
    //   → sin(θ)=-fwd.x/|fwd.xz|, cos(θ)=-fwd.z/|fwd.xz|
    //   → θ=atan(-fwd.x, -fwd.z)
    //   验证: fwd=(1,0,0)向右飞→θ=atan(-1,0)=-π/2→头: x'=-sin(-π/2)=1=+X ✓头朝右
    //         fwd=(0,0,-1)向远处飞→θ=atan(0,1)=0→头保持-Z ✓
    //
    // Step2 绕X轴(pitchH): 旋转YZ平面, 抬高/降低头部
    //   Rx(θ): y'=y*cos-z*sin, z'=y*sin+z*cos
    //   头(0,0,-1)经Rx(θ): y'=sin(θ), z'=-cos(θ)
    //   要头朝上(y'>0)→sin(θ)>0→θ>0
    //   蝶/蜂/甲虫: pitchH = +0.7854(45°朝上) + velPitch(跟随垂直速度)
    //   蜻蜓/豆娘: pitchH = velPitch (与xz平面平行, 无偏置)
    if(type==16u){
        // === 朝向输入源 = CS持久化EMA方向(水平) + 原始vel(垂直, trust门控) ===
        // emaC/emaS: CS侧速度方向EMA(cos,sin) — 悬停时保持(冻结), 高速时=速度方向。
        // 编码: yawRaw=atan(-vx,-vz), emaC=cos(yawRaw), emaS=sin(yawRaw)
        //       → EMA方向角=atan(emaS,emaC); 单位水平前向=(-emaS,0,-emaC)
        float emaC = pdF(base+12);  // angVel.x 复用 = EMA cos
        float emaS = pdF(base+11);  // rotation.w 复用 = EMA sin
        float emaLen = length(float2(emaC, emaS));
        float spdH = length(pVel.xz);
        // trust与CS同参: 悬停(<50px/s)=0, 巡航(>90px/s)=1
        float trust = smoothstep(50.0, 90.0, spdH);

        // yaw基准角: EMA方向(悬停冻结); 出生未建立EMA时退回原始速度方向+低速混合
        float yawTgt;
        if(emaLen > 0.01){
            yawTgt = atan2(emaS, emaC);
        } else {
            float3 fwd = pVel;
            float fwdLen3D = length(fwd);
            if(fwdLen3D < 1.0){
                float blend = fwdLen3D / 1.0;  // 0→默认方向(头朝-Z), 1→真实方向
                fwd = lerp(float3(0.0, 0.0, -1.0), fwd / max(fwdLen3D, 0.001), blend);
            }
            yawTgt = atan2(-fwd.x, -fwd.z);
        }

        int isv = clamp((int)texIdxF_early - 148, 0, 9);

        // 变换顺序: 先Pitch(局部俯仰)后Yaw(世界转向)!
        // 原因: Pitch绕X轴旋转YZ分量, 对头(0,0,-1)产生Y分量(头朝上);
        //       然后Yaw绕Y轴旋转XZ分量, 把头转到飞行水平方向.
        //       如果先Yaw后Pitch, yaw后头的Y/Z=0, Rx不再产生Y偏移→头部不会朝上!

        // Step1: Pitch — 绕X轴旋转, 抬高头部 (在yaw之前, 局部空间)
        // 头(0,0,-1)经Rx(θ): y'=sin(θ), z'=-cos(θ)
        // pitchH>0→y'>0→头朝上 ✓
        // velPitch乘trust — 悬停时pitch→0(身体水平, 真实蜻蜓悬停姿态),
        //        悬停vel.y微扰噪声不再引起俯仰抖动; 巡航时完整跟随垂直机动。
        float velPitch = atan2(pVel.y, max(spdH, 0.001)) * trust;
        float pitchH = velPitch;  // 基础: 跟随垂直速度
        // 蝶/蜂/甲虫(isv!=6,7): 头部45°朝上偏置
        // 炫彩蝶展示模式: 头不抬起, 俯视正对(头向上翅膀展平)
        if(isv == 8 && uInsectDisplayMode > 0.5){
            pitchH = 0.0;  // 展示: 头正对相机 (强制0, 不随速度俯仰 — 翅膀展平)
        } else if(isv != 6 && isv != 7){
            pitchH += 0.7854;  // +45°: 头朝上
        }
        // 限制俯仰范围: ±60°(防止翻转)
        pitchH = clamp(pitchH, -1.0472, 1.0472);
        float pca = cos(pitchH), psa = sin(pitchH);
        // Rx(pitchH): y'=y*cos-z*sin, z'=y*sin+z*cos
        float rpy_x = rp.y*pca - rp.z*psa;
        float rpz_x = rp.y*psa + rp.z*pca;
        rp = float3(rp.x, rpy_x, rpz_x);
        float rny_x = rn.y*pca - rn.z*psa;
        float rnz_x = rn.y*psa + rn.z*pca;
        rn = float3(rn.x, rny_x, rnz_x);
        float rty_x = rtan.y*pca - rtan.z*psa;
        float rtz_x = rtan.y*psa + rtan.z*pca;
        rtan = float3(rtan.x, rty_x, rtz_x);
        float rby_x = rbit.y*pca - rbit.z*psa;
        float rbz_x = rbit.y*psa + rbit.z*pca;
        rbit = float3(rbit.x, rby_x, rbz_x);

        // Step2: Yaw — 绕Y轴旋转, 头对齐飞行水平方向 (在世界空间)
        // 头现在是(sin(pitchH), 0, -cos(pitchH)) (pitch后), Y不变
        // Ry(θ): x'=x*cos+z*sin, z'=-x*sin+z*cos
        // 验证: 向右飞(vel=(1,0,0))→yawTgt=-π/2→头x'方向=+X ✓
        //
        // yaw=CS持久化朝向(angVel.w, 见cs_physics状态机),
        //   高速(>90px/s)CS已EMA平滑追踪; 悬停(<50px/s)CS冻结朝向。
        //   yawTgt=EMA方向角(块首已算, 悬停冻结); VS端仅做轻度渲染微调:
        //   高速25%, 悬停0 — 渲染与物理状态一致且连续。
        float yawCur = pdF(base+15);  // angVel.w = CS持久化朝向
        yawCur = glMod(yawCur + 3.14159265, 6.2831853) - 3.14159265;  // 归一化[-π,π]
        float alignBlend = trust * 0.25;  // 0~0.25: 悬停0, 高速0.25
        float dyaw = yawTgt - yawCur;
        dyaw = glMod(dyaw + 3.14159265, 6.2831853) - 3.14159265;      // 最短弧
        float yawH = yawCur + dyaw * alignBlend;
        if(isv == 8 && uInsectDisplayMode > 0.5){
            yawH = 0.0;  // 展示: 头朝-Z(相机), 不随速度转向 — 翅膀左右对称展开
        }
        float yca = cos(yawH), ysa = sin(yawH);
        // Ry(yawH): x'=x*cos+z*sin, z'=-x*sin+z*cos
        float rpx_y = rp.x*yca + rp.z*ysa;
        float rpz_y = -rp.x*ysa + rp.z*yca;
        rp = float3(rpx_y, rp.y, rpz_y);
        float rnx_y = rn.x*yca + rn.z*ysa;
        float rnz_y = -rn.x*ysa + rn.z*yca;
        rn = float3(rnx_y, rn.y, rnz_y);
        float rtx_y = rtan.x*yca + rtan.z*ysa;
        float rtz_y = -rtan.x*ysa + rtan.z*yca;
        rtan = float3(rtx_y, rtan.y, rtz_y);
        float rbx_y = rbit.x*yca + rbit.z*ysa;
        float rbz_y = -rbit.x*ysa + rbit.z*yca;
        rbit = float3(rbx_y, rbit.y, rbz_y);
    }

    // === 飞鸟真3D航向 (与鱼/昆虫同构): 头≡3D速度方向 ===
    // 语义: yaw(CS角度平滑, angVel.w)对齐水平速度 atan(-vx,-vz);
    //       pitch(CS pitchEMA状态机, extra2.z编码)对齐垂直速度 → 头≡3D速度
    //       (构造性无倒飞; 俯仰经τEMA惯性平滑, 非瞬时跟随)。
    // 视角滑条(camPitch)在Step3自然旋转mesh: 俯视看背/平视正侧影/仰视看腹,
    // 与鱼/昆虫渲染语义统一 — 鸟在3D空间的姿态随飞行方向真实变化。
    // 变换顺序: 先Pitch(局部俯仰)后Yaw(世界转向) — 与昆虫/鱼heading一致
    // (先Yaw后Pitch时yaw后头的Y/Z=0, Rx不再产生Y偏移→头部不会朝上)。
    if(type==5u){
        float emaC5 = pdF(base+12);  // angVel.x: yaw方向EMA cos (CS写)
        float emaS5 = pdF(base+11);  // rotation.w: yaw方向EMA sin (CS写)
        float emaLen5 = length(float2(emaC5, emaS5));
        float spdH5 = length(pVel.xz);
        // 门限低于CS(20/45): CS已按巡航速度门控, VS只需"有可信速度"做pitch/微调
        float trust5 = smoothstep(20.0, 45.0, spdH5);
        float yawTgt5;
        if(emaLen5 > 0.01){
            yawTgt5 = atan2(emaS5, emaC5);
        } else {
            // EMA未建立(出生首帧) → 原始速度方向 (iyv出生已对齐同公式)
            yawTgt5 = (spdH5 > 0.5) ? atan2(-pVel.x, -pVel.z) : 0.0;
        }
        float yawCur5 = pdF(base+15);  // angVel.w: CS持久化航向
        yawCur5 = glMod(yawCur5 + 3.14159265, 6.2831853) - 3.14159265;
        float dyaw5 = glMod(yawTgt5 - yawCur5 + 3.14159265, 6.2831853) - 3.14159265;
        float yawH = yawCur5 + dyaw5 * (trust5 * 0.25);
        // Pitch: 消费CS pitchEMA状态机(τ≈0.33s EMA+不对称快充+水平速信任门+
        // 软死区, extra2.z编码-4.0守卫域) — 原直取瞬时atan2(vy,|vxz|)为俯仰
        // 跳变源(边界反弹vy翻转/8Hz扇翅/航段切换1:1瞬时映射=短距离快速俯仰,
        // 违反飞行惯性), 鱼管线同构已证EMA状态机为标准解。出域(未初始化/
        // Lua fx通道占用)回退原始atan2×trust5零回归。
        float rawPB5 = pdF(base+26);   // extra2.z: CS pitchEMA编码槽
        float pitchH5 = (rawPB5 > -6.0 && rawPB5 < -2.6)
                      ? clamp(rawPB5 + 4.0, -1.05, 1.05)
                      : clamp(atan2(pVel.y, max(spdH5, 0.001)) * trust5, -1.05, 1.05);
        // Step1: Pitch — 绕X轴(局部): 头(0,0,-1)经Rx(θ): y'=sinθ → pitchH>0头朝上
        float pca5 = cos(pitchH5), psa5 = sin(pitchH5);
        float rpy5 = rp.y*pca5 - rp.z*psa5;
        float rpz5 = rp.y*psa5 + rp.z*pca5;
        rp = float3(rp.x, rpy5, rpz5);
        float rny5 = rn.y*pca5 - rn.z*psa5;
        float rnz5 = rn.y*psa5 + rn.z*pca5;
        rn = float3(rn.x, rny5, rnz5);
        float rnyT5 = rnr.y*pca5 - rnr.z*psa5;
        float rnzT5 = rnr.y*psa5 + rnr.z*pca5;
        rnr = float3(rnr.x, rnyT5, rnzT5);
        float rty5 = rtan.y*pca5 - rtan.z*psa5;
        float rtz5 = rtan.y*psa5 + rtan.z*pca5;
        rtan = float3(rtan.x, rty5, rtz5);
        float rby5 = rbit.y*pca5 - rbit.z*psa5;
        float rbz5 = rbit.y*psa5 + rbit.z*pca5;
        rbit = float3(rbit.x, rby5, rbz5);
        // Step2: Yaw — 绕Y轴(世界): 头对齐水平飞行方向
        // Ry(θ): x'=x*cos+z*sin, z'=-x*sin+z*cos; 头(0,0,-1)→(-sinθ,0,-cosθ)
        float yca5 = cos(yawH), ysa5 = sin(yawH);
        float rpx5 = rp.x*yca5 + rp.z*ysa5;
        float rpz5y = -rp.x*ysa5 + rp.z*yca5;
        rp = float3(rpx5, rp.y, rpz5y);
        float rnx5 = rn.x*yca5 + rn.z*ysa5;
        float rnz5y = -rn.x*ysa5 + rn.z*yca5;
        rn = float3(rnx5, rn.y, rnz5y);
        float rnxT5 = rnr.x*yca5 + rnr.z*ysa5;
        float rnzT5y = -rnr.x*ysa5 + rnr.z*yca5;
        rnr = float3(rnxT5, rnr.y, rnzT5y);
        float rtx5 = rtan.x*yca5 + rtan.z*ysa5;
        float rtz5y = -rtan.x*ysa5 + rtan.z*yca5;
        rtan = float3(rtx5, rtan.y, rtz5y);
        float rbx5 = rbit.x*yca5 + rbit.z*ysa5;
        float rbz5y = -rbit.x*ysa5 + rbit.z*yca5;
        rbit = float3(rbx5, rbit.y, rbz5y);
    }

    // 鱼头对齐速度. mesh姿态=世界heading: 速度先经Rx(−锚角)常量旋入
    // mesh水平系(Y=体轴竖直), mesh终角仍Rx(θ) → 头≡世界速度, 游动/姿态不读
    // 实时θ(纯相机: 顶点与pos同view刚体变换)。
    if(type==6u){
        float3 aimF = (length(pVel) > 1.0) ? normalize(pVel) : float3(0.0, 0.0, -1.0);
        // 世界系(水面xy, z=水深+背朝上) → mesh水平系: Rx(−fishAnchorAng)常量
        // (锚90°: (x,y,z)→(x,z,−y); 特写展台锚0°恒等)
        float cCamF = cos(fishAnchorAng), sCamF = sin(fishAnchorAng);
        // 基准是常量锚角(世界姿态与视角无关), 禁回退实时camPitchAng
        // (Rx(−θ)预旋转=heading随视角重算=伪3D"旋转模型", 禁用)
        aimF = float3(aimF.x,
                    aimF.y * cCamF + aimF.z * sCamF,
                    -aimF.y * sCamF + aimF.z * cCamF);
        // 俯仰直接消费CS pitchEMA状态机(cs_physics: 目标=atan(vz,|vx,vy|),
        // τ≈0.4s EMA+不对称快充+低速信任门+软死区, 编码存typeColor.z=base+18
        // =pitchEMA-4.0)。pitchEMA与pitchRaw同域同符号(锚90°: aimF.y
        // ≡vz), 直接替换零约定差异; 解码守卫rawH∈(-6.0,-2.6)与诊断端
        // (particle_system_opengl)同源, 用户自定义色相[0,361)/本色-1
        // 出域→回退原始atan(零回归)。行为驱动: pitchEMA由CS行为状态机平滑,
        // 非硬编码改写位置/方向。
        float rawHF = pdF(base+18);
        // 锚90°(世界系)门控: pitchEMA目标=atan(vz,|vx,vy|)与锚90°旋转后
        // pitchRaw=atan(aimF.y=vz,|aimF.xz|=|vx,vy|)同域同符号; 特写展台锚0°
        // 时mesh局部俯仰基准=世界y≠pitchEMA的z基准 → 回退原始atan零回归。
        float pitchHF = (fishAnchorAng > 0.5 && rawHF > -6.0 && rawHF < -2.6)
                      ? clamp(rawHF + 4.0, -1.30, 1.30)
                      : atan2(aimF.y, max(length(aimF.xz), 1e-4));
        // 渲染头朝向唯一权威=CS heading EMA槽(base+11/12, 真角度
        // EMA+单帧角步钳+trust低速冻结)。全带消费EMA: 60fps钳步2400°/s
        // (转弯速度×2后C-start 0.1s×180°=1800°/s不受损, 转弯跟随τ0.0625s),
        // 连续大步零瞬跳;
        // trust=0冻结保持, 行为驱动(CS状态机平滑, 非硬编码)。
        float yawHF;
        {
            float latS = pdF(base+11);
            float latC = pdF(base+12);
            float2 lat = float2(latS, latC);
            if(dot(lat, lat) < 0.25) lat = float2(0.0, 1.0);   // 出生退化+x
            else lat = normalize(lat);
            yawHF = atan2(lat.x, lat.y);
        }
        float pcaF = cos(pitchHF), psaF = sin(pitchHF);
        float rpy_xF = rp.y*pcaF - rp.z*psaF;
        float rpz_xF = rp.y*psaF + rp.z*pcaF;
        rp = float3(rp.x, rpy_xF, rpz_xF);
        float rny_xF = rn.y*pcaF - rn.z*psaF;
        float rnz_xF = rn.y*psaF + rn.z*pcaF;
        rn = float3(rn.x, rny_xF, rnz_xF);
        // 真实法线同步旋转 (heading pitch)
        float rnyT_xF = rnr.y*pcaF - rnr.z*psaF;
        float rnzT_xF = rnr.y*psaF + rnr.z*pcaF;
        rnr = float3(rnr.x, rnyT_xF, rnzT_xF);

        float ycaF = cos(yawHF), ysaF = sin(yawHF);
        // 远侧眼剔除 — 眼quad法线局部(±1,0,0), 经yaw(ycaF,ysaF)+camPitch
        // (cca=cos(camPitchAng)≥0)旋转后z分量=∓ysaF*cca。相机在+Z侧(viewZ=cameraDist
        // -worldPos.z, FS"N.z<0=背面"同源印证) → z分量<0=背面朝相机=远侧眼。
        // 游向无关(任意yaw符号都正确)。远侧眼镜像到近侧对称位置(与近侧眼顶点重合:
        // 同UV同相位零撕裂), 法线x同步翻转→与近侧眼完全一致。
        // |ysaF|<0.05死区: 正面对称视角双眼均在轮廓边缘, 不剔除。
        if(abs(ysaF) > 0.05 && muv.x > 5.5 && muv.x < 6.5 && ((rp.x > 0.0) == (ysaF > 0.0))){
            rp.x = -rp.x;
            rn.x = -rn.x;
            rnr.x = -rnr.x;
        }
        float rpx_yF = rp.x*ycaF + rp.z*ysaF;
        float rpz_yF = -rp.x*ysaF + rp.z*ycaF;
        rp = float3(rpx_yF, rp.y, rpz_yF);
        float rnx_yF = rn.x*ycaF + rn.z*ysaF;
        float rnz_yF = -rn.x*ysaF + rn.z*ycaF;
        rn = float3(rnx_yF, rn.y, rnz_yF);
        // 真实法线同步旋转 (heading yaw)
        float rnxT_yF = rnr.x*ycaF + rnr.z*ysaF;
        float rnzT_yF = -rnr.x*ysaF + rnr.z*ycaF;
        rnr = float3(rnxT_yF, rnr.y, rnzT_yF);
        float rtx_yF = rtan.x*ycaF + rtan.z*ysaF;
        float rtz_yF = -rtan.x*ysaF + rtan.z*ycaF;
        rtan = float3(rtx_yF, rtan.y, rtz_yF);
        float rbx_yF = rbit.x*ycaF + rbit.z*ysaF;
        float rbz_yF = -rbit.x*ysaF + rbit.z*ycaF;
        rbit = float3(rbx_yF, rbit.y, rbz_yF);
    }
    //   (世界heading, 锚系恒定量), 再Rx(θ)=Rx(camEffAng)·body_world — 与pos环绕
    //   Rx(camEffAng=θ−anchor)严格同view刚体变换(纯相机语义, 恒等式:
    //   θ = camEffAng + anchor)。游向≡体轴, 任意视角刚体一致。
    // 原理: 绕X轴旋转矩阵 Rx(ang)作用于Y/Z分量:
    //   y' = y*cos - z*sin, z' = y*sin + z*cos
    //   俯视(+90°): +Y(背/翅法线)→+Z(朝相机) → 看到背部; 仰视(-90°)看到腹部
    // 正确性: rp/rn/rtan/rbit全部用同一旋转矩阵, 保持空间一致性
    // flake billboard 跳过camPitch — quad恒面向相机(俯/仰视角下仍正对镜头)
    // mesh视图角: 默认=camPitchAng; 静态mesh域(17)=0正对屏幕 —
    // 正交投影(persp=1)语义=mesh投影位置/尺寸严格等于世界坐标:
    // 旋转mesh会使投影尺寸≠size(立方体转24°垂直投影2.63×size>2×size
    // =相邻方块重叠), 破坏"钉平面"契约。面间明暗由FS光照/注入承担
    float meshViewAng = camPitchAng;
    if(uBehaviorAlias(min((uint)ti, 63u)) == 17u) meshViewAng = 0.0;
    if(!flakeBB){
        float cca=cos(meshViewAng), csa=sin(meshViewAng);
        // 位置
        float ry = rp.y*cca - rp.z*csa;
        float rz = rp.y*csa + rp.z*cca;
        rp = float3(rp.x, ry, rz);
        // 法线
        float rny = rn.y*cca - rn.z*csa;
        float rnz = rn.y*csa + rn.z*cca;
        rn = float3(rn.x, rny, rnz);
        // 真实法线同步旋转 (camPitch) — FS软件背面剔除用
        float rnyT = rnr.y*cca - rnr.z*csa;
        float rnzT = rnr.y*csa + rnr.z*cca;
        rnr = float3(rnr.x, rnyT, rnzT);
        // 切线
        float t_y = rtan.y*cca - rtan.z*csa;
        float t_z = rtan.y*csa + rtan.z*cca;
        rtan = float3(rtan.x, t_y, t_z);
        // 副切线
        float b_y = rbit.y*cca - rbit.z*csa;
        float b_z = rbit.y*csa + rbit.z*cca;
        rbit = float3(rbit.x, b_y, b_z);
    }
    // 眼quad视图空间深度偏置 — 眼球贴附体表(凸出仅0.0044)后深度差不足以
    // 稳赢体表z-test(透视深度分辨率0.011@z_view60) → 旋转全部完成后对眼顶点直接
    // 向相机(+Z)推0.010: 屏幕XY完全不变(persp项0.15%可忽略), 任何yaw/俯仰都无
    // 轮廓凸起, 深度差0.0044+0.010=0.0144>0.011恒胜体表。

    // 原生系鱼朝相机=+z(camPitch旋转后), 眼偏置回rp.z
    if(type==6u && muv.x > 5.5 && muv.x < 6.5) rp.z += 0.010;
    // 炫彩蝶展示模式(uInsectDisplayMode=1): mesh质心居中补偿, 正式飞行(0)不受影响
    // (头向上展平姿态下质心偏上偏右, mesh偏移 +0.28,+1.33)
    if(uInsectDisplayMode > 0.5 && type == 16u){
        int isvDisp = clamp((int)texIdxF_early - 148, 0, 9);
        if(isvDisp == 8){
            rp.xy += float2(0.28, 1.33);
        }
    }
    vNormalVS = rn;
    vNormalTrueVS = rnr;   // 真实几何法线(未被盘面钳制污染) — FS遮挡判定
    vTangentVS = rtan;
    vBitangentVS = rbit;
    vInitLife = initLife;
    vImpact = length(impactDir) > 0.01 ? normalize(impactDir) : float2(0.0, 0.0);
    vImpactStr = impactStr;
    // 体积粒子禁止随 Z 放大冲镜 (depthF 会让靠近镜头的团块遮满屏)
    // t6鱼群改mesh实体, 从体积列表移除
    bool isVol=(type==7u||type==9u||type==10u||type==11u||type==12u||type==14u||type==15u);
    float dF=isVol ? 1.0 : (1.0+pos.z*0.001);
    float screenScale = uScreenSize.y / 1080.0;
    if(isVol) screenScale = lerp(1.0, screenScale, 0.35);
    float sizeMul = 1.0;
    if(type==7u){
        if(splashW >= 1.5) sizeMul = 1.2;       // 同独立水波
        else if(splashW >= 0.5) sizeMul = 0.345; // 同独立水花(缩小后)
        else sizeMul = 1.15;
    }
    if(type==9u) sizeMul = 1.35;
    if(type==10u) sizeMul = 1.55;
    if(type==11u){
        // 云雾: 补偿 volCloudCore 可见半径 (~0.58) 和 ext.x
        // 目标: 可见云宽 = 2 * paramSize
        // 可见全宽 ≈ 0.58 * volExtX * size = 2 * paramSize → sizeMul = 2/(0.58*volExtX)
        sizeMul = 2.0 / (0.58 * volExtX);
    }
    if(type==12u){
        // 烟雾: 统一按云雾基准补偿(ext=1.0), per-variant宽窄由volCloudCore scl控制
        // 对齐云雾补偿结构 2/(0.58*ext.x) — t12等轴ext=smkFat,
        // 物理侧尺寸已按发射基准×1.35二次有界化 → 口径与云雾同构, 成本对齐。
        // ×(1.7/1.35): 满龄可见口径锚定「基准×1.7」(t11语义是基准×2)。
        // 固定位置烟雾10团垂直链堆叠在~300px范围内(升速42px/s×8s), quad宽
        // ~2900px时每像素5-6层×STEPS次raymarch → 25ms尖峰触发aq降级链
        // (阴影开关+特效档切换=用户看到的"每几秒闪现横条")。口径×0.85
        // → 峰值~15ms进入60fps预算, aq静止, 横条消失。视觉上烟团略收敛,
        // 与云雾同密度观感。
        sizeMul = (1.7 / (0.58 * max(volExtX, 0.1))) * (1.0 / 1.35);
    }
    if(type==14u) sizeMul = 0.345;
    if(type==15u) sizeMul = 1.2;
    if(type==6u){
        // 物种体长比例 — 单chunk基础mesh全长0.432, 物种体型
        // 由kFishScale(动画块)拉伸后fullLenF=0.432×sz; spScale=体长层级:
        //   以小鱼当前尺寸为基准1 — 小鱼1.00/大鱼3.00/
        //   锦鲤5.00(红金同)/鲑鱼4.00; 群槽5-9=对应成员物种dup(5小鱼群/6大鱼群/
        //   7锦鲤群/8鲑鱼群/9洄游群)
        // 可见全长 = 1.75 × size × spScale[fsv] (×screenScale); size默认10
        int fsvS = clamp((int)texIdxF-62, 0, 9);
        static const float spScale[10]={1.00,3.00,5.00,5.00,4.00,1.00,3.00,5.00,4.00,4.00};
        static const float fullLenF[10]={0.713,0.713,0.613,0.613,0.799,0.713,0.713,0.613,0.799,0.799}; // 0.432×kFishScale.sz (小鱼sz1.65同大鱼)
        sizeMul = (spScale[fsvS] * 1.75) / fullLenF[fsvS];
        // 出生=纯尺寸渐变(墙钟) —
        // 出生时刻存extra.z槽(base+22, cs_emit/cpuBurstEmitFish写入
        // uElapsedTime+0.6偏移编码, 配额语义">0.5"恒成立; 物理CS活鱼期间
        // 从不写extra.z)。1px→全尺寸0.9s平滑长大; 解码
        // (uTime+0.6)-stamp≡粒子真实年龄(与stamp写入同源env_.time域)。
        float birthStamp = pdF(base+22);
        // 淡入=0.66s线性 1px→全尺寸 — 出生即1px且每帧匀速可感知长大;
        // 淡出同步0.66s(见deathScale)。
        float growW = clamp(((uTime + 0.6) - birthStamp) * 1.5151515, 0.0, 1.0);
        float pxFull = size * sizeMul * fullLenF[fsvS] * screenScale;
        float onePx = 1.0 / max(pxFull, 1.0);
        float remainSecVS = vLifeRatio * initLife;
        float deathScale = smoothstep(0.0, 0.66, remainSecVS);
        sizeMul *= lerp(onePx, 1.0, growW) * deathScale;
        // 逆风侧(洄游mode3)/固定位置(mode4)鱼**上小下大** — 图片底部原大小
        // (×1.0), 图片顶部×(1−T), 线性过渡; T=水波透视效果参数(Ripple emitter
        // vfxE, uRippleB.x同源, 无独立滑条)。v=图片高度坐标(底=1/顶=0), 由
        // uFishMaskRect鱼域→mask局部换算(与cs_physics maskLocal19同源, 含旋转)。
        // 门控=fishWaterF单一(水面鱼=透视上小下大, 全图/顶部/底部/逆风侧/
        // 固定位置一律生效)。出生渐变mix(1px→全尺寸)与本因子相乘=出生即按
        // 当前高度透视正确。
        // #10443: 全屏(mode5)鱼不遵守水面mask鱼上小下大规则 — 恒原大小
        // (整屏覆盖语义, 与水面mask域无关; T21置0旁路整块)。
        if(fishWaterF > 0.5){
            int emIdP = (int)pdF(base+21);
            if(emIdP >= 0 && emIdP < uEmitterWindCount){
                float T21 = clamp(uRippleB.x, 0.0, 1.0);
                float emModeP = emitters[emIdP].extraParams.x;   // emitPositionMode
                if(emModeP > 4.5 && emModeP < 5.5) T21 = 0.0;
                if(T21 > 0.003){
                    float2 d21 = float2(pos.x - uFishMaskRect.x,
                                    uFishMaskRect.y - pos.y);
                    float2 l21 = float2(
                        uWaterMaskCosSin.x*d21.x + uWaterMaskCosSin.y*d21.y,
                        -uWaterMaskCosSin.y*d21.x + uWaterMaskCosSin.x*d21.y);
                    float v21 = clamp(l21.y / max(2.0*uFishMaskRect.w, 1.0)
                                      + 0.5, 0.0, 1.0);
                    // 参考域=**水域纵向范围** — 按水域v区间[uFishPerspSpan.x=水顶,
                    // .y=水底]重映射: 水域顶=×(1-T)满量程上小下大, 全图水域
                    // 区间[0,1]语义不变。出生即按当前高度透视正确(grow渐变与
                    // 本因子相乘)。
                    float vS21 = clamp((v21 - uFishPerspSpan.x)
                                     / max(uFishPerspSpan.y - uFishPerspSpan.x,
                                            0.001), 0.0, 1.0);
                    sizeMul *= 1.0 - T21 * (1.0 - vS21);
                }
            }
        }
    }
    if(type==8u){
        // 雪雹家族尺寸 — 雪flake薄而宽×1.15 / 冰雹0.55基准(可见半径≈0.42×
        // param×0.55≈37px@1080p) / 陨石1.15+大石感(陨石≫冰雹)
        int hv=clamp((int)texIdxF-uTexBase(8),0,9);
        float baseMul;
        if(hv<=3)     baseMul = 1.15 * lerp(0.85, 1.10, clamp(frac(seed*0.037),0.0,1.0));
        else if(hv<=5) baseMul = 0.55 * ((hv==5) ? 1.12 : 1.00);
        else          baseMul = 1.15 + 0.05*(float)(hv-6);
        if(hv==4){
            float rndSz = frac(sin(seed*0.0521)*43758.5453);
            baseMul *= lerp(0.70, 1.45, rndSz);
        }
        sizeMul = baseMul;
    }
    if(type==16u){
        // 昆虫: 每种variant有独立mesh, 不需要额外缩放
        sizeMul = 1.0;
        // 出生scale-up + 死亡scale-down: 固定0.66秒
        // 淡入: 从0.3倍→1.0倍(0.66秒), 淡出: 从1.0倍→0.3倍(最后0.66秒)
        float ageSecVS = (1.0 - vLifeRatio) * initLife;
        float remainSecVS = vLifeRatio * initLife;
        float birthScale = smoothstep(0.0, 0.66, ageSecVS);
        float deathScale = smoothstep(0.0, 0.66, remainSecVS);
        float fadeScale = birthScale * deathScale;
        sizeMul *= lerp(0.3, 1.0, fadeScale);
    }
    if(isVol){
        float cap=64.0;
        if(type==7u){
            if(splashW < 0.5) cap=28.0;
            else if(splashW < 1.5) cap=32.0; // 雨配套水花可见 (size~70*0.345)
            else cap=130.0; // 同独立水波
        }
        else if(type==9u) cap=150.0;
        else if(type==10u) cap=160.0;
        else if(type==11u) cap=2500.0;
        // 烟雾 cap 1600 — 固定位置烟雾10团垂直链完全重叠,
        // 满龄size=基准307×1.35(物理生长)×2.559(VS补偿)=1060 → quad宽4700px;
        // 超出屏幕的quad区域raymarch后alpha≈0无视觉贡献(密度场有效半径0.92
        // 在盒内, 屏外部分纯浪费填充率)。1600=4K屏高, 覆盖最大可见需求。
        else if(type==12u) cap=1600.0;
        else if(type==15u) cap=130.0;
        else if(type==14u) cap=40.0;  // #10150: 雹落水水花冠(60-96px×0.345=21-33)
        size = min(size * sizeMul, cap);
    } else size *= sizeMul;
    // === Phase1: 真正的3D透视投影 ===
    // 需求来源: 昆虫3D模型需要透视效果(近大远小), 不是正交投影
    // 数据来源: pos(粒子位置, 已含camPitch深度偏移), rp(mesh顶点偏移, 已含flap+roll/pitch+camPitch旋转)
    //           size(粒子尺寸), screenScale(屏幕缩放, 基准1080p)
    // 原理: 世界空间合成 worldPos = pos + rp*size, 然后透视除法
    //   cameraDist = screenH*2: 相机距离(像素), 提供有效透视(Z=±500时persp=0.81~1.30, 近大远小明显)
    //   viewZ = cameraDist - worldPos.z: 视图空间深度(正值=在相机前方)
    //   persp = focalLen / viewZ: 透视缩放因子(近大远小)
    //   screenPos = worldPos.xy * persp: 透视投影后的屏幕坐标
    // 正确性: pos和rp均已含camPitch旋转 → worldPos在"相机对齐空间" → 透视投影正确
    if(!isVol){
        // === 光晕溢出pass: isv>=8发光昆虫放大mesh (uHaloPass=1) ===
        // mesh顶点向外扩展1.4倍, 产生mesh外光晕像素 (非additive, over blend)
        float3 rpHalo = rp;
        if(uHaloPass == 1 && type == 16u){
            int isvH = clamp((int)texIdxF - 148, 0, 9);
            if(isvH >= 8){
                // 只放大翅膀(X/Y平面), 不放大Z避免前后穿透
                rpHalo.xy *= 1.4;
                rpHalo.z *= 0.9;
            }
        }
        // 旧"透视扭曲vfxB正弦位移"已禁用(与水波高度场无关); 真折射走mode4
        // 高度场梯度分支(与ps_render背景完全同源, 仅mode4固定位置水面鱼)
        if(false){}
        // 世界空间顶点: 粒子位置 + mesh偏移 × size × RT_H/1080
        // size与其他粒子同为1080基准 → RT尺寸变化时屏幕大小恒∝图片高
        float3 worldPos = float3(pos.x + rpHalo.x * size * screenScale,
                             pos.y + rpHalo.y * size * screenScale,
                             pos.z + rpHalo.z * size * screenScale);
        // cameraDist/focalLen用世界域尺寸(uWorldScreen)而非RT(uScreenSize):
        // pos是世界域坐标(如3840×2160), RT可能仅1024×704 → cameraDist远小于
        // 世界高度 → z±220时persp跳变20%; cameraDist=worldH*2=4320 →
        // persp≈1.0(z=0), z±220仅±5%平滑变化
        float camH = max(uWorldScreen.y, uScreenSize.y); // 世界域高度(回退RT)
        float cameraDist = camH * 2.0;
        float focalLen   = camH * 2.0;
        // 全屏鱼缸(动态类型texIdxF>=160)取景重调: C=f=2H时persp(z)=1/(1−z/2H)
        // ∈[0.8,1.333]: 近半域的域边缘鱼中心投影×persp直接推到屏外(世界
        // x=1805@z=+1080 → 屏幕1805×1.333=2407, 中心出屏487px, 盒钳/域内缩
        // 治不了=投影层问题)。C=f=8.5H(允许域缘大鱼头/尾出屏≈半条):
        //   persp(0)=1.0 z=0平面满屏1:1(域缘贴屏缘, 无中央缩水);
        //   persp∈[0.941,1.0625] 近大远小温和保留;
        //   域缘鱼中心最大渲染1805×1.0625=1918≤1920 = **中心恒在屏内**;
        //   最坏=域缘朝外大鱼的鱼头/尾出屏≈半条(可接受)。
        // 仅动态鱼缸(texIdxF>=160), 内置鱼群/桌面模式不受影响。
        if(type == 6u && texIdxF >= 160.0){
            cameraDist = camH * 8.5;
            focalLen   = camH * 8.5;
        }
        // #2073: 内置鱼群全图(0)/全屏(5)取景重调 — 相机后移鱼域z上界
        // (uFishCamBack, CPU=env boundMaxZ; 域xy已由CPU收紧到RT×0.94):
        // 1:1平面(persp=1)从z=0推到域最近端 → 全域persp≤1, 域缘鱼投影
        // 向屏心收缩恒在图片/屏幕内(过冲+z余量由0.94×域缘裕度覆盖);
        // focalLen不变=域最近端平面视觉基准, 远小透视(17%级)保留。
        // 相机取景语义: 整个鱼域盒(D−zMax前方)在视锥内。
        if(type == 6u && texIdxF < 160.0 && uFishCamBack > 0.5){
            int emIdCb = (int)pdF(base+21);
            if(emIdCb >= 0 && emIdCb < uEmitterWindCount){
                float emF = emitters[emIdCb].extraParams.x;  // emitPositionMode
                if(emF < 0.5 || emF > 4.5)                    // 全图0/全屏5
                    cameraDist += uFishCamBack;
            }
        }
        // 视图空间Z (正值=在相机前方, 负值=在相机后方应被裁剪)
        float viewZ = cameraDist - worldPos.z;
        float viewZRaw = viewZ;   // #9888 clamp前原始深度 (3D判定用)
        // 接近镜头淡出: viewZ太小时(靠近相机)平滑淡出, 避免突然消失
        // type6鱼禁用nearFade(鱼特写viewZ波动会被smoothstep边缘吞掉;
        // 鱼是屏内受控实体无贴脸语义)
        vNearFade = smoothstep(cameraDist * 0.05, cameraDist * 0.15, viewZ);
        if(type == 6u) vNearFade = 1.0;
        viewZ = max(viewZ, cameraDist * 0.08);  // 防止除零和透视反转
        // 视图空间位置 (供FS dFdx/dFdy计算真实面法线和透视校正)
        float3 viewPos = float3(worldPos.x, worldPos.y, viewZ);
        vLocalPos = viewPos;
        // 透视除法: 屏幕坐标 = 世界XY × (焦距/深度)
        float persp = focalLen / viewZ;
        // 静态mesh域(17): 正交投影 — 位置/尺寸严格等于世界坐标(钉平面语义)
        if(uBehaviorAlias(min((uint)ti, 63u)) == 17u){
            persp = 1.0;
            vNearFade = 1.0;
        }
        float2 screenPos = worldPos.xy * persp;
        // ── 海洋3D水下判定 v2 (#9888 坐标对齐): 粒子在对齐海洋世界的3D
        //    高度坐标 y (按特性约束的运动空间, oceanTypeHeight) vs 波面
        //    (y=0±waveH 软过渡) — 鱼群恒水下折射层, 空中实体恒水上直绘层。
        if (uOceanAlignA.x > 0.5) {
            float yW = oceanTypeHeight(type, uBehaviorAlias(min((uint)ti, 63u)));
            vUnder = 1.0 - smoothstep(-uOceanAlignB.w, uOceanAlignB.w, yW);
        } else {
            vUnder = 0.0;
        }
        // ── 鱼群水波折射 (GL自有水波sim直采) ──
        // dx11ripples 以 perturbance*∇h 偏移采样位置(内容随波位移);
        // 鱼每顶点采样同一GL波场 → 顶点间折射梯度不同 → 鱼随波变形, 与背景折射同源
        // (含透视上弱下强+高度衰减+风生微波, 波形与DX侧非逐波同步但事件同源)。
        // 门控=水面鱼标志(CPU按发射器锚点×水面线框mask/图片范围判定):
        // 只有发射位置在水面线框范围内才有折射, 非水面鱼零折射。
        if(uRippleE.z > 0.5 && type == 6u){
            int emIdRf = (int)pdF(base+21);
            if(emIdRf >= 0 && emIdRf < uEmitterWindCount){
                if(emitters[emIdRf].viewParams.y > 0.5){
                    // sim域=全FBO [0,1]² (gl_FragCoord域, v向上): screenPos是中心化px
                    // (x∈[-W/2,+W/2], y向上, 原点=屏心) → 直接归一化, 无翻转无矩形换算
                    float2 hfUV = (screenPos + uScreenSize * 0.5) / max(uScreenSize, float2(1.0,1.0));
                    // 容差越界: 边缘鱼顶点钳位采样(单鱼跨边仍受波), 远离才整体跳过
                    if(all(hfUV > float2(-0.12,-0.12)) && all(hfUV < float2(1.12,1.12))){
                        float pRf = clamp(uRippleB.x, 0.0, 1.0);
                        // 大步长(0.018UV)对称差分求∇h — 波场缓变, 小步长会撕碎鱼面;
                        // Snell小角: 视线过波面偏折 ∝ -∇h (系数并入perturbance)
                        float stR = 0.018;
                        float2 dUx = float2(stR, 0.0);
                        float2 dUy = float2(0.0, stR);
                        float2 hfC = clamp(hfUV, float2(0.02,0.02), float2(0.98,0.98));
                        float2 clRf = float2(0.002, 0.998);
                        // GLSL texture()在VS中=LOD0(base level); DX11 VS禁用隐式LOD
                        // Sample() → SampleLevel(...,0) 语义等价 (GL: texture(uRippleHF,...))
                        float hX1 = uRippleHF.SampleLevel(s0, clamp(hfC + dUx, clRf, clRf), 0.0).r;
                        float hX0 = uRippleHF.SampleLevel(s0, clamp(hfC - dUx, clRf, clRf), 0.0).r;
                        float hY1 = uRippleHF.SampleLevel(s0, clamp(hfC + dUy, clRf, clRf), 0.0).r;
                        float hY0 = uRippleHF.SampleLevel(s0, clamp(hfC - dUy, clRf, clRf), 0.0).r;
                        float2 offset = -float2(hX1 - hX0, hY1 - hY0) * 1.4;  // 视线向坡度下坡偏折
                        // per-vertex风噪windRippleOffset已删(全频毛细波顶点欠采样混叠);
                        // 接入风浪涌浪低通版windSwellOffset(背景ps_render同源: 满风
                        // slope~0.87, 与背景50px扭曲同级) — 平静sim(无雨滴/鼠标扰动)时
                        // 鱼折射不再≡0, 与背景波光粼粼同步。
                        // windRipple语义域=图片UV(+v=下, dx11ripples同源), hfUV=GL域
                        // (+y=上) → 喂函数前y翻转, 输出offset.y再翻回, 否则波纹方向
                        // 上下镜像
                        float3 swellRf = windSwellOffset(float2(hfUV.x, 1.0 - hfUV.y),
                                                       float3(uRippleC.xy, uRippleC.z), uRippleD);
                        offset += float2(swellRf.x, -swellRf.y);
                        // 统一×pert(折射幅度滑条控制强度, 与背景iuv2=iuv+off×pert同语义)
                        offset *= uRippleB.y;
                        // 透视: 触发点越高折射越弱 (hfUV.y向上: 顶=1 → 1-hfUV.y=顶部0底部1)
                        offset *= lerp(1.0, lerp(0.30, 1.25, 1.0 - hfUV.y), pRf);
                        // 高度衰减 (底部全量, 顶部按pRf衰减)
                        offset *= max(1.0 - pRf * hfUV.y, 0.1);
                        // 封顶0.0035最终UV≈7px@1080p/13px@4K(轮廓平滑弯扭上限;
                        // 更大会同心弧阶梯撕裂); 图案级扭曲全权由FS per-pixel承担
                        // — 无撕裂风险
                        float offTot = length(offset);
                        if(offTot > 0.0035) offset *= 0.0035 / offTot;
                        // ps_render语义: 输出像素p采样 iuv2 = iuv + offset*pert
                        // → 内容从源位置q移到显示位置 p = q - offset*pert (负号, 跟随背景内容位移)
                        screenPos -= offset * uScreenSize;
                    }
                }
            }
        }
        // NDC深度: 标准透视深度 near=0.08·cameraDist(与viewZ钳同源)/
        // far=2·cameraDist, z_ndc∈[−1(near),+1(far)]正序+GPU透视校正插值 —
        // 线性映射+gl_Position.w=1会使三角形内深度=屏幕空间仿射插值≠真实1/z
        // 双曲(鱼体深跨度ΔZ~200px@ΣZ~8000时中点误差≈(ΔZ)²/(2ΣZ)≈2.5px,
        // 两鱼深度差小于此=遮挡翻转闪烁)。
        // 雹/纸/鱼三个真深度pass统一正序; 透明合并pass不测深度零影响;
        // cs_mesh_sort排序键独立(鱼pass用fishIdx直绘不排序)。
        float znM = cameraDist * 0.08;
        float zfM = cameraDist * 2.0;
        float zNdcM = (zfM + znM) / (zfM - znM)
                    - (2.0 * zfM * znM) / ((zfM - znM) * viewZ);
        o.pos = float4(screenPos / (uScreenSize * 0.5), zNdcM, 1.0);
    } else {
    // === 体积粒子: raymarch投影 ===
    vNearFade = 1.0;  // 体积粒子不做接近镜头淡出
    vUnder = 0.0;     // 云雾/烟雾高空实体, 恒水上层 (#9888)
    float perspStrength = 0.05;
    float worldZPersp = pos.z * 0.0005f;
    float perspFactor = 1.0 / (1.0 + worldZPersp + rp.z * perspStrength);
    float2 sp2 = pos.xy + rp.xy * size * dF * perspFactor * screenScale;
    float meshZContrib = rp.z * size * 0.08;
    float depthNDC=clamp((pos.z + meshZContrib)*0.0005,0.0,0.99);
    // GL: gl_Position.z=depthNDC*2-1 (NDC[-1,1], 窗口深度=(z+1)/2=depthNDC)
    // D3D: NDC z∈[0,1]直映射窗口深度 → o.pos.z=depthNDC 即与GL窗口深度
    // 逐位一致(附录A裁定#11; 原样照搬*2-1会使z<0被近平面裁掉)
    o.pos=float4(sp2/(uScreenSize*0.5),depthNDC,1.0);
    }
vUV=muv; vTexIdx=(int)pdF(base+17);
 float hue=pdF(base+18),lit=pdF(base+19);
float alpha=pdF(base+20);
// hue/lit/alpha实时读emitter表: typeParams.zw=(hue+sat小数, lightness)与
// sizeDir.w=面板不透明度, 每帧随uploadEmitterData上传(与vEmLight/vEmAniso
// 实时同源) — 出生快照仅作无归属emitter(extra.y=emId无效)时的回退;
// 关闭自定义色(z=-1)→回本色。alpha无关闭哨兵(雨/未开自定义色时始终可调,
// CPU端无条件写paramAlpha_), 故归属有效即覆盖; 死槽占位(lastLiveEmitter_)
// 保留末值, 与hue/lit降级一致。
int emIdC = (int)pdF(base+21);   // 块作用域外重读(上文emId不可见)
if(emIdC >= 0 && emIdC < uEmitterWindCount){
    float hueEm = emitters[emIdC].typeParams.z;
    hue = hueEm;
    if(hueEm >= 0.0) lit = emitters[emIdC].typeParams.w;
    alpha = emitters[emIdC].sizeDir.w;
}
// hue<0: 随机模型 → 贴图经典色 (禁止 (-1,1,1) 伪青蓝)
// pitchEMA编码(base+18恒负)与合法用户色相[0,360)分域: CS端hueHoldB保证
// 合法色相让位pitchEMA不覆盖; hue<-0.5=编码防御域, 走本色/随机模式。
// 合法色相(0≤hue<360)按昆虫同源路径 hsl2rgb(hue,lit,sat)→vColor →
// FS注入(fs_fish_skin)旋转贴图色相(零硬编码ID, 动态域通用)。
if(hue < 0.0f){
vAtlasColor=1;
    // 炫彩蝶(isv==8, vTexIdx==156)默认初始颜色 = 紫色 C834F5
    // (meshClassicRGB(16) 是通用昆虫蓝, 不适合炫彩蝶; 小精灵isv9默认走纹理黄色)
    if(type==16u && vTexIdx==156){
        vColor=float4(200.0/255.0, 52.0/255.0, 245.0/255.0, alpha);
    }else if(type==16u && vTexIdx==157){
        // 小精灵(isv==9)默认金色 FFDF07 — 与纹理本色同源(#10188: halo色取
        // vColor, 通用昆虫蓝会把光晕染蓝)
        vColor=float4(255.0/255.0, 223.0/255.0, 7.0/255.0, alpha);
    }else{
        vColor=float4(meshClassicRGB(type),alpha);
    }
}else{
vAtlasColor=0;
// typeColor.z 编码: 整数部分=hue, 小数部分=saturation override
float satOverride = frac(hue);
hue = floor(hue);
float sat=0.8;
 if(type==0u)sat=0.7;else if(type==1u)sat=0.8;else if(type==2u)sat=0.85;
else if(type==3u)sat=0.12;else if(type==4u)sat=0.95;else if(type==5u)sat=0.95;
else if(type==6u)sat=0.80;else if(type==7u)sat=0.04;else if(type==8u)sat=0.03;
else if(type==9u)sat=0.85;else if(type==10u)sat=0.95;else if(type==11u)sat=0.04;
else if(type==12u)sat=0.08;else if(type==13u)sat=0.95;
 else if(type==14u||type==15u)sat=0.45;
 else if(type==16u)sat=0.80;
 if(satOverride > 0.001) sat = satOverride;
 // 云雾: L=1 时 HSL 无色相; 有饱和度时压低 L 让自定义色可见
 float litUse=lit;
 if((type==11u||type==12u) && sat>0.04) litUse=min(lit, 0.78);
 vColor=float4(hsl2rgb(glMod(hue,360.0)/360.0,litUse,sat)*(1.0+litUse*0.35),alpha);
}
// 方向光照 — per-emitter lightParams (roll°,pitch°,strength)
// 全类型按粒子归属emitter读取(vEmLight, main开头已填) — per-type表仅无归属回退
// 默认(0,0,1)→ L=normalize(0.3,0.4,0.8) 保持原始look
{
    float4 lightParams = vEmLight;
    // 光照表全0(无归属+无emitter类型): 用默认光, 否则恒黑
    if(lightParams.x == 0.0 && lightParams.y == 0.0 &&
       lightParams.z == 0.0 && lightParams.w == 0.0){
        lightParams = float4(90.0, 0.0, 1.0, 1.0);
    }
    float rollRad  = radians(lightParams.x);
    float pitchRad = radians(lightParams.y);
    float lStr     = clamp(lightParams.z, 0.0, 2.0);
    // pitch向roll屏幕方位俯仰插值(与FS fsLightDir同构, 语义单一):
    //   L = cos(p)·[Rz(roll)·L0] + sin(p)·(−cos,sin,0) — pitch=0不旋转,
    //   (90,90)→(0,1,0)天顶直射背部, (270,90)底光, 180逆光
    float cr = cos(rollRad), sr = sin(rollRad);
    float3 A = float3(cr*0.3 - sr*0.4, sr*0.3 + cr*0.4, 0.8);
    float3 B = float3(-cr, sr, 0.0);
    float3 L = normalize(cos(pitchRad)*A + sin(pitchRad)*B);
    // 光照强度: 0=几乎纯黑(0.08环境光), 1=默认(0.30环境+0.70方向), 2=强光
    // ambient乘ambCoef(环境光系数滑条) → lStr=0且ambCoef=0 → vLight=0 → 全黑
    // (方向项dirAmt随lStr独立归零, 环境光系数只门控环境分量)
    float ambient = lerp(0.08, 0.30, clamp(lStr, 0.0, 1.0))
                  * clamp(lightParams.w, 0.0, 1.0);
    float dirAmt = lStr * 0.70;
    // 双面光照(two-sided): 鱼类mesh软法线在绕序下整体朝内 →
    // 背面片(法线z<0)翻转后受光, 封闭体正面无影响, 双面渲染的鳍板/背面片光向正确
    float3 rnLit = (rn.z < 0.0) ? -rn : rn;
    vLight = ambient + max(0.0, dot(rnLit, L)) * dirAmt;
}
// vRim: 掠射角因子 — 供FS各向异性和复眼高光使用
// 需求来源: 各向异性需要掠射角信息; 复眼需要边缘高光
// 数据来源: rn(VS中已含flap+roll/pitch+camPitch旋转的法线), V=(0,0,1)(视线方向)
// 原理: 法线正对相机(法线z≈1)→dot≈1→rim≈0(正面无散射);
//       法线侧对相机(法线z≈0)→dot≈0→rim≈1(掠射角散射强)
// 正确性: rn已含camPitch旋转 → 平视时翅法线≈(0,0,1)→rim≈0;
//         俯视时camPitch把翅法线旋转→z减小→rim增大 → 掠射角散射增强 ✓
vRim=pow(1.0-max(0.0,dot(rn,float3(0,0,1))),2.0);
// 各向异性改用屏幕空间面法线, 不再需要VS传法线
// vNormal = rn; // (removed)
 vGlow=0.0;
 if(type==4u)vGlow=1.0;else if(type==9u)vGlow=0.0;
 else if(type==10u)vGlow=0.0;else if(type==13u)vGlow=0.0;
 // 昆虫: 发光强度绝对控制 — vfxB=0即全熄(含虚幻种类)。
 // 种类默认值由初始化路径提供: 面板切换变体vfxB_=ic.glow(虚幻1.0/其他0),
 // RPC emitters.add同源默认(particle_registry rpcMakeEmitter)
 else if(type==16u){
   vGlow = clamp(emVfx.y, 0.0, 1.5); // per-emitter发光(多昆虫发射器不再互串)
 }
 // DEBUG-SIL-FISH: 已禁用 — 保留 NAN-GUARD 作精确定位
 vType=type;
 // === 闪烁: 只对发光类型生效 ===
 float blinkFreq=0.0;
  if(type==4u)blinkFreq=(vTexIdx==47)?1.2:3.0; // 萤火虫(slot47)慢闪
 else if(type==9u)blinkFreq=3.5; // 轻闪, 禁止整段灭灯
 // Fire: 体积噪声自带闪烁, 禁止硬 blink 导致狂闪/验收抓黑帧
 else if(type==13u)blinkFreq=4.0;
 if(blinkFreq>0.5){
 float phase=frac(sin(seed*0.013)*43758.5453)*6.2831853;
 float bt=uTime*6.2831853;
 float blinkRaw=sin(blinkFreq*bt+phase)*0.6+sin(blinkFreq*2.7*bt+phase*1.3)*0.4;
  vBlink=0.3+0.7*(0.5+0.5*blinkRaw);
 }else{
  vBlink=1.0;
  }
}   // ← 主body块结束(与VSMain开头的局部镜像块配对)

    // 局部镜像 varying → 输出结构体 (早退return路径已单独写o字段)
    o.vUV=vUV; o.vColor=vColor; o.vTexIdx=vTexIdx; o.vLifeRatio=vLifeRatio;
    o.vGlow=vGlow; o.vLight=vLight; o.vRim=vRim; o.vBlink=vBlink;
    o.vNearFade=vNearFade; o.vType=vType; o.vAtlasColor=vAtlasColor;
    o.vLocalPos=vLocalPos; o.vNormalVS=vNormalVS; o.vNormalTrueVS=vNormalTrueVS;
    o.vTangentVS=vTangentVS; o.vBitangentVS=vBitangentVS; o.vSplash=vSplash;
    o.vVel=vVel; o.vSeed=vSeed; o.vFishFin=vFishFin; o.vAge=vAge;
    o.vInitLife=vInitLife; o.vImpact=vImpact; o.vImpactStr=vImpactStr;
    o.vEmLight=vEmLight; o.vCamPitch=vCamPitch; o.vEmAniso=vEmAniso;
    o.vEmNormal=vEmNormal; o.vWindDrv=vWindDrv; o.vWindDir=vWindDir;
    o.vMeshPos=vMeshPos; o.vUnder=vUnder;
    return o;
}




