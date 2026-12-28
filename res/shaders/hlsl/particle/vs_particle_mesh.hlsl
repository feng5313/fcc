// ============================================================================
// hlsl/particle/vs_particle_mesh.hlsl — mesh pass 顶点着色器
// (DX11 移植自 glsl/particle/vs_particle_mesh.glsl, 逐段忠实转换)
// build-bump ocean-impact-phys11: 导入模型接触网格不走旧mesh pass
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
//   t19 StructuredBuffer<float4> skinVB — 蒙皮 2×float4/顶点 [idx][w]
//   t38 Texture2D<float4> boneTex — RGBA32F, x=槽*4+列 y=类型行
//   b3  cbuffer SkinMeshCB — int4 uSkinInfo[64] (x=启用 y=矩阵数 z=行)
//   鱼群/鱼类扩展(行为域6, 鱼pass uCurrentType=-2)不读以上三项:
//   游动是 VS 体轴行波(type/vs_fish_*), 输入必须是绑定空间顶点。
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
//       int   uTypeVariantCountArr[16][4];               // reg 4173..4188 (64 int 按4/reg)
//       float uGlobalWind[2]; float _pGW[2];             // reg 4189
//       float uShadowVP[4][4];                           // reg 4190..4193 #2566 光空间VP(行主序)
//   };
//   uCurrentType: -1=合并 / -2=鱼 / -3=不透明真深度 / -4=#2566模型阴影caster
//                 (仅beh17/18, 输出uShadowVP×worldPos光空间clip, 无FS)
// ============================================================================
// 池t0=结构化SRV(stride128; D3D11禁structured+RAW双misc标志→无RAW字节视图)。
// Pool128与CS Particle(decl_core: 8×float4)同布局; 死代码消除后仅取所需float4分量。
struct Pool128 { float4 f[8]; };
StructuredBuffer<Pool128> particleData : register(t0);
// float流访问器: 全局float下标i → 粒子(i>>5)第((i>>2)&7)个float4的(i&3)分量
float pdF(int i) { return particleData.Load(i >> 5).f[(i >> 2) & 7][i & 3]; }
StructuredBuffer<uint>   meshIdx      : register(t6);
StructuredBuffer<float4> meshVerts    : register(t4);
StructuredBuffer<float4> skinVB       : register(t19);
Texture2D<float4>        boneTex      : register(t38);
StructuredBuffer<int4>   meshInfo     : register(t5);
StructuredBuffer<int>    meshVarOff   : register(t11);
StructuredBuffer<float4> varParams    : register(t13);
// #2605 morph target模块(t20/t21): 增量流+声明表 — type/vs_morph.hlsl
StructuredBuffer<float4> morphVB      : register(t20);
StructuredBuffer<int4>   morphInfo    : register(t21);
Texture2D                uRippleHF    : register(t37);
Texture2D<float4>        uOceanSurfV  : register(t44); // #11328 波面信息图(遮挡判定)
SamplerState             s0           : register(s0);   // linear + clamp

cbuffer SkinMeshCB : register(b3) {
    int4 uSkinInfo[64]; // x=启用 y=矩阵数 z=行
};
float4x4 loadBone(int row, int bone) {
    return float4x4(
        boneTex.Load(int3(bone * 4 + 0, row, 0)),
        boneTex.Load(int3(bone * 4 + 1, row, 0)),
        boneTex.Load(int3(bone * 4 + 2, row, 0)),
        boneTex.Load(int3(bone * 4 + 3, row, 0)));
}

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
    float4 uTypeDensityArr[16];         // uTypeDensity[64] #2412: per-type水中密度(0=禁用浮力;
                                        // 按实际屏幕位置判定水下折射层; 按原始类型id)
    float2 uGlobalWind;                 // 全局风等效向量(微风+声浪换算; 粒子面板风废除后
                                         // 纸折态/云雾平流方向统一风源)
    float2 _pGW;
    // #2566 模型方向光阴影: 光空间VP(行主序; uCurrentType==-4 caster pass消费)
    float4 uShadowVP0;                  // 行0
    float4 uShadowVP1;                  // 行1
    float4 uShadowVP2;                  // 行2
    float4 uShadowVP3;                  // 行3
    float4 uLightNdc;                   // 粒子NDC→全屏点光NDC
};
// GLSL uniform 数组按 4/reg 打包(规范2C) — 同名访问函数保持语义
int   uTexBase(int i)        { return uTexBaseArr[(i) >> 2][(i) & 3]; }
uint  uBehaviorAlias(uint i) { return uBehaviorAliasArr[(i) >> 2][(i) & 3]; }
int   uTypeDepthMode(uint i) { return uTypeDepthModeArr[(i) >> 2][(i) & 3]; }
int   uTypeVariantCount(uint i){ return uTypeVariantCountArr[(i) >> 2][(i) & 3]; }
float uTypeWindFactor(uint i){ return uTypeWindFactorArr[(i) >> 2][(i) & 3]; }
float uTypeDensity(uint i)   { return uTypeDensityArr[(i) >> 2][(i) & 3]; }

// 昆虫per-emitter参数: 粒子 extra.y=发射器索引 → 该发射器的vfx/光照/各向异性/法线
// (多昆虫发射器不再互相覆盖参数; 非昆虫类型仍用上面的per-type表)
// ⚠ 布局与 uploadEmitterData EmitterGPUData 严格一致 (14×vec4=224B)
// 发射器核心结构单一真源(#3113): 布局探针+CPU侧static_assert双侧锁定
#include "hlsl/particle/common/decl_structs.hlsl"
#include "hlsl/particle/common/leaf_curl.hlsl"
StructuredBuffer<EmitterGPU> emitters : register(t3);

// 通用GPU morph target模块(#2605): t20增量流/t21声明表, blend shape混合
#include "type/vs_morph.hlsl"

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
    if (type == 4u) return 3.0;                                // 流光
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
    float4 vFloat : TEXCOORD32;                  // #2990 浮体水线: x=顶点到局部波面有符号px距离(+水上/−吃水),
                                                //   yz=水域UV(泡沫噪声域), w=泡沫带宽px (w=0→无水面交互)
    float4 vFloatX : TEXCOORD33;                 // #2990 泡沫平流偏移.xy(uv域, 随水流+时间) + z=泡沫强度(波高联动)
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
    // #2990 浮体水线接触(x=有符号px距离/yz=水域UV/w=带宽) + 泡沫平流与强度
    float4 vFloat = float4(0.0, 0.0, 0.0, 0.0);
    float4 vFloatX = float4(0.0, 0.0, 0.0, 0.0);

{
    // per-emitter varying默认值 (两处早退return路径也会写undefined — 统一先赋)
    vEmLight=float4(0.0,0.0,0.0,0.0); vEmAniso=float4(0.0,0.0,0.0,0.0); vEmNormal=float4(0.0,0.0,0.0,0.0); vFishFin=0.0;
    vMeshPos=float3(0.0,0.0,0.0);   // #2585: type6条件赋值+尾部无条件写回 → fxc X4000未初始化警告
    // GPU-driven: 实例→压缩后的活粒子索引 (compact CS 每帧生成)
    int pi=(int)meshIdx[gl_InstanceID];
    // bitonic排序填充槽哨兵=0xffffffff → 剔除 (防particleData越界读)
    if(pi==int(0xFFFFFFFFu)){
    // 哨兵槽 → 离屏丢弃 (bitonic排序填充的无效槽位)
    o.pos=float4(0,-10,1,1);o.vUV=float2(0,0);o.vColor=float4(0,0,0,0);o.vTexIdx=0;o.vLifeRatio=0;o.vGlow=0;o.vLight=0;o.vCamPitch=0;o.vRim=0;o.vBlink=1.0;o.vType=99u;o.vAtlasColor=0;o.vVel=float3(0,0,0);o.vSeed=0.0;o.vAge=0.0;o.vImpact=float2(0,0);o.vImpactStr=0.0;o.vWindDrv=0.0;o.vWindDir=float2(0.0,0.0);return o;
    }
    int base=pi*32; // 每粒子32f(8*vec4=128B, 尾部extra2/extra3=扩展自定义状态槽)
    float typeF=pdF(base+16);
#ifdef VS_FORCE_TYPE
    // #2597 B2: per-type宿主特化钩子(vs_mesh_fish.hlsl等6宿主) — 专批
    // 索引列表由cs_compact保证同类型(原始type精确分流), typeF编译期
    // 常量化 → 全部type==X分支前端常量折叠(宿主单元~20-60KB)。
    // mega-draw/caster/-3各pass画meshIdx残(不含已分流类型)继续uber
    // (不定义宏, 零行为变化); uCurrentType裁剪链保留作运行时防御。
    // ⚠VS_HOST_FISH例外: 鱼批fishIdx=tDom6全收(内置t6+动态鱼缸bh6),
    // 动态鱼mesh寻址ti须保留原始typeF(meshInfo自有命名空间) — 仅折叠
    // 行为分支(type), typeF/ti保持运行时(vs_mesh_fish定义)。
    #ifndef VS_HOST_FISH
    typeF = (float)VS_FORCE_TYPE;
    #endif
#endif
    float life=pdF(base+7);
    float initLife=pdF(base+10);
    vLocalPos=float3(0,0,0); vSplash=0.0;
     int ft=(int)typeF;
      // 深度模式分流(#2077): depthMode类型的不透明粒子(alpha≥0.5)由真深度
      // pass(uCurrentType==-3)绘制, 合并pass(-1)剔除防双绘; 半透明粒子
      // (玻璃/低alpha态)仍走合并pass透明混合 — 材质透明度自动分流
      // #2600: 轻飘物v6-8气球封闭实体并入 — 透明管线无深度测试时同mesh
      // 背面片元后画覆盖正面(约50%随roll, 观感=法线反转/碎片), LEQUAL
      // 硬遮挡根治; 蒲公英/羽毛/泡泡/碎片(开放面片/薄膜半透)不并
      float texIdxF_opq = pdF(base + 17);
      bool balloonDom = (ft == 2 && texIdxF_opq >= 28.0 && texIdxF_opq <= 30.0);
      bool opqMesh = ((uTypeDepthMode(min((uint)ft, 63u)) == 1) || balloonDom)
                  && (pdF(base + 20) >= 0.5);
      // 动态鱼类别(≥17且行为域6)由鱼类专属pass绘制(fishIdx列表+z-test,
      // uCurrentType=-2), 合并pass(-1)剔除防双绘
      bool dynFishX = ((uint)ft >= 17u) && (uBehaviorAlias(min((uint)ft, 63u)) == 6u)
                   && (uCurrentType != -2);
       // 内置t6同理 — 鱼类专属pass(-2)豁免, 合并pass(-1)剔除防双绘
       // (双绘=鱼pass真z-test正确遮挡被合并pass无深度重画覆盖 → 远侧鳍/尾盖回体表)
       // #2566: -4=模型阴影caster pass — 仅静态mesh域(beh17/18=泡泡/自注册模型)绘制
       bool shadowDom = (uCurrentType == -4) &&
                        (uBehaviorAlias(min((uint)ft, 63u)) == 17u ||
                         uBehaviorAlias(min((uint)ft, 63u)) == 18u);
        if(life<=0.0
         ||(uCurrentType>=0&&ft!=uCurrentType)
         ||(uCurrentType==-3&&!opqMesh)
         ||(uCurrentType==-4&&!shadowDom)
         ||(uCurrentType==-1&&(ft==6||ft==3||ft==8||ft==9||ft==10||ft==13||ft==14||ft==15||dynFishX||opqMesh))){
     // life耗尽/类型不匹配 → 离屏丢弃
     // t3纸片移出合并pass — 深折V形粒子间排序键(-z)接近, bitonic结果随
     // compact顺序每帧翻转→交替覆盖闪烁(z-fighting) → 纸片专属真深度pass(硬遮挡)
     o.pos=float4(0,-10,1,1);o.vUV=float2(0,0);o.vColor=float4(0,0,0,0);o.vTexIdx=0;o.vLifeRatio=0;o.vGlow=0;o.vLight=0;o.vCamPitch=0;o.vRim=0;o.vBlink=1.0;o.vType=99u;o.vAtlasColor=0;o.vVel=float3(0,0,0);o.vSeed=0.0;o.vAge=0.0;o.vImpact=float2(0,0);o.vImpactStr=0.0;o.vWindDrv=0.0;o.vWindDir=float2(0.0,0.0);return o;
    }
      // 动态类型: ti 保持**原始类型**(meshInfo[ti] 每类型自有mesh命名空间;
      // 行为域 type 经 uBehaviorAlias 重映射, mesh寻址不受重映射影响)
      int ti=clamp(uCurrentType>=0?uCurrentType:(int)typeF,0,63);
#ifdef VS_FORCE_TYPE
      #ifndef VS_HOST_FISH   // #2597 B2: 动态鱼ti保留原始typeF(见上方钩子注释)
      ti = VS_FORCE_TYPE;   // 宿主变体表寻址编译期常量(专批uCurrentType==t恒等)
      #endif
#endif
     int sv=meshInfo[ti].x,nv=meshInfo[ti].y;
     if(meshInfo[ti].w >= 2){o.pos=float4(0,-10,1,1);o.vBlink=1.0;o.vWindDrv=0.0;o.vWindDir=float2(0.0,0.0);return o;}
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
        // 萤火虫光晕只需两个三角形，普通甲虫没有光晕。
        if(ti==16 && uHaloPass==1 && fvidx==5 && vi>=6){
            o.pos=float4(0,-10,1,1); return o;
        }
        if(uHailPassMode==1 && !(flakeBB && vi<6)){
            o.pos=float4(0,-10,1,1);o.vUV=float2(0,0);o.vColor=float4(0,0,0,0);o.vTexIdx=0;o.vLifeRatio=0;o.vGlow=0;o.vLight=0;o.vCamPitch=0;o.vRim=0;o.vBlink=1.0;o.vType=99u;o.vAtlasColor=0;o.vVel=float3(0,0,0);o.vSeed=0.0;o.vAge=0.0;o.vImpact=float2(0,0);o.vImpactStr=0.0;o.vWindDrv=0.0;o.vWindDir=float2(0.0,0.0);return o;
        }
        if(uHailPassMode==2 && flakeBB){
            o.pos=float4(0,-10,1,1);o.vUV=float2(0,0);o.vColor=float4(0,0,0,0);o.vTexIdx=0;o.vLifeRatio=0;o.vGlow=0;o.vLight=0;o.vCamPitch=0;o.vRim=0;o.vBlink=1.0;o.vType=99u;o.vAtlasColor=0;o.vVel=float3(0,0,0);o.vSeed=0.0;o.vAge=0.0;o.vImpact=float2(0,0);o.vImpactStr=0.0;o.vWindDrv=0.0;o.vWindDir=float2(0.0,0.0);return o;
        }
        float3 mpos; float2 muv; float3 mnor=float3(0,0,0); float3 mnorTrue=float3(0,0,0);
        // #2662: 器物/模型域(behavior17/18)真UV切线基 — 供FS结构化法线贴图
        // T/B对齐(u向梯度正确; 旧固定mesh X/Y基对旋转体侧壁/box顶面错向)。
        // 展开流vi-1/vi+1=同三角形邻居 → 数值差分解2x2得∂pos/∂u,∂pos/∂v;
        // 退化(det≈0极点cap)回退mesh X/Y轴=原行为。蒙皮/变形前基向量
        // (原始mesh系, 后续与mnor同链旋转)
        float3 lTan=float3(1.0,0.0,0.0); float3 lBit=float3(0.0,1.0,0.0);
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
            // #2662 数值切线(蒙皮前原始顶点; 邻居=同tri展开流±1)
            if(uBehaviorAlias(min((uint)ti, 63u)) == 17u
               || uBehaviorAlias(min((uint)ti, 63u)) == 18u){
                int tBase = vi - vi % 3;
                int na = tBase + (vi + 1) % 3;
                int nb = tBase + (vi + 2) % 3;
                float4 e0=meshVerts[(sv+na)*2];
                float4 e0b=meshVerts[(sv+na)*2+1];
                float4 e1=meshVerts[(sv+nb)*2];
                float4 e1b=meshVerts[(sv+nb)*2+1];
                float2 dUV1=float2(e0.w,e0b.x)-muv;
                float2 dUV2=float2(e1.w,e1b.x)-muv;
                float3 dP1=e0.xyz-mpos;
                float3 dP2=e1.xyz-mpos;
                float detT = dUV1.x*dUV2.y - dUV1.y*dUV2.x;
                if(abs(detT) > 1e-9){
                    float3 tT=(dP1*dUV2.y - dP2*dUV1.y)/detT;
                    float3 tB=(dP2*dUV1.x - dP1*dUV2.x)/detT;
                    float tlT=length(tT), tlB=length(tB);
                    if(tlT>1e-6 && tlB>1e-6){
                        lTan=tT/tlT; lBit=tB/tlB;
                    }
                }
            }
            // 鱼pass(-2)是统一分支: 本 draw 全部顶点走 vs_fish_* 体轴动画,
            // 不读骨骼缓冲。行为域6再挡动态鱼扩展被画进其他 pass 的情况。
            [branch]
            if (uCurrentType != -2) {
                if (uBehaviorAlias(min((uint)ti, 63u)) != 6u && uSkinInfo[ti].x != 0) {
                    float4 bidx = skinVB[(sv + vi) * 2];
                    float4 bw = skinVB[(sv + vi) * 2 + 1];
                    if (bw.x > 0.0 || bw.y > 0.0 || bw.z > 0.0 || bw.w > 0.0) {
                        int brow = uSkinInfo[ti].z;
                        int mc = uSkinInfo[ti].y;
                        // loadBone 用列向量填 float4x4 行 → mul(v, M) 才是列主序 M*v
                        float3 sp = 0;
                        float3 sn = 0;
                        float4 P = float4(mpos, 1.0);
                        float4 Nn = float4(mnor, 0.0);
                        if (bw.x > 0.0) { int bi = (int)bidx.x; if (bi >= 0 && bi < mc) { float4x4 M = loadBone(brow, bi); sp += bw.x * mul(P, M).xyz; sn += bw.x * mul(Nn, M).xyz; } }
                        if (bw.y > 0.0) { int bi = (int)bidx.y; if (bi >= 0 && bi < mc) { float4x4 M = loadBone(brow, bi); sp += bw.y * mul(P, M).xyz; sn += bw.y * mul(Nn, M).xyz; } }
                        if (bw.z > 0.0) { int bi = (int)bidx.z; if (bi >= 0 && bi < mc) { float4x4 M = loadBone(brow, bi); sp += bw.z * mul(P, M).xyz; sn += bw.z * mul(Nn, M).xyz; } }
                        if (bw.w > 0.0) { int bi = (int)bidx.w; if (bi >= 0 && bi < mc) { float4x4 M = loadBone(brow, bi); sp += bw.w * mul(P, M).xyz; sn += bw.w * mul(Nn, M).xyz; } }
                        float nl = length(sn);
                        if (nl > 1e-9) sn /= nl;
                        mpos = sp;
                        mnor = sn;
                        mnorTrue = sn;
                    }
                }
            }
        }
        // 通用morph target混合(#2605 t20/t21): base+Δ流按权重混合 —
        // 一切家族形变/旋转前的模型本体级形变(未声明类型单Load零开销)
        meshMorphApply(mpos, mnor, mnorTrue, min((uint)typeF, 63u),
                       uTexBase((int)min(typeF, 63u)), texIdxF_early,
                       vi, (int)pdF(base + 21));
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
            // 17=泡泡(内置mesh quad); 18=静态mesh域(kBehaviorStaticMesh
            // =ParticleType::Count, Bubble加入后自17漂移至18 ⚠内置增类须同步):
            // 恒平视θ=0 — pos锚定屏幕平面+mesh/法线零旋转, 家族A环绕相机/视角滑条无效
            if(thDomVa == 17u || thDomVa == 18u) camPitchAng = 0.0;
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
#ifdef VS_FORCE_TYPE
        // #2597 B2: 宿主特化 — 内置类型alias恒等(identity), 常量化后全部
        // 行为分支编译期折叠(语义严格等价: compact按原始t分流内置id)
        type = (uint)VS_FORCE_TYPE;
#else
        type = uBehaviorAlias(min(type, 63u));
#endif
        // 烟/雾(#12902①): 云组szHi重算已删 — uTypeVfx[12].w=typeVfx_[12][3]
        // =tp.sizeBase固定表值(px), 重算覆盖会丢弃发射端滑条D与CS物理生长;
        // 云烟统一=发射随机30%~100%(cs_emit_post)+CS物理生长, VS零重算。
        if(type==11u || type==12u){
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
        bool firefly = false;
        float lampHz = 0.0;
        float4 emVfx = uTypeVfx[16];   // 回退: per-type表 (单发射器/越界时行为一致)
        {
            int emId = (int)pdF(base+21); // extra.y = 发射器索引
            if(emId >= 0 && emId < uEmitterWindCount){
                if(type==16u){
                    emVfx = float4(emitters[emId].velParams.w,   // x=vfxA 翅膀频率
                                 emitters[emId].velParams.y,   // y=vfxB 发光强度
                                 emitters[emId].velParams.z,   // z=vfxC 鼠标吸引
                                 uTypeVfx[16].w);
                    firefly = emitters[emId].typeParams.x == 4.0;
                    if(firefly){
                        lampHz = clamp(emVfx.x, 0.0, 20.0);
                        vSplash = clamp(emitters[emId].emitShift.z, -1.0, 1.0); // 昆虫域：带符号灯强
                        emVfx.xy = float2(20.0, 0.0);
                    }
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

        if(type == 0u && builtinLeaf(ti, fvidx)) {
            LeafCurl curl = sampleLeafCurl(fvidx, seed);
            mpos = leafSurface(curl, shapeParam, muv, mnor, lTan);
            mnorTrue = mnor;
            lBit = cross(mnor, lTan);
        } else if(type <= 1u) {
            deformLeaf(mpos, mnor, muv, shapeParam, seedN);
        }

        #include "type/vs_type2.hlsl"

        // 普通纸片0.6秒摊平；纸带浸水后停止空中颤动，6秒缓慢解卷。
        float paperFlatW = 1.0;
        float paperTime = uTime;
        float paperSpin = pdF(base + 30);
        float paperSpeed = length(float3(pdF(base+4), pdF(base+5), pdF(base+6)));
        if(type==3u && pdF(base + 24) > 0.5){
            float sinceW = max(uTime - pdF(base + 27), 0.0);
            if(fvidx==8){
                paperTime = pdF(base + 27);
                paperSpeed = pdF(base + 31);
                sinceW *= 0.1;
            }
            paperFlatW = 1.0 - smoothstep(0.0, 0.6, sinceW);
        }
        #include "type/vs_type3.hlsl"
        if(type==3u && (fvidx==7 || fvidx==8)) mnorTrue = mnor;

        #include "type/vs_snowmesh.hlsl"

        #include "type/vs_fish_a.hlsl"

        #include "type/vs_bird_a.hlsl"

        #include "type/vs_insect_a.hlsl"

        // 甲虫纵轴为+Z，灯器中心位于体长的86%。光晕中心随身体一起变换。
        if(uHaloPass == 2 && !firefly){ o.pos=float4(0,-10,1,1); return o; }
        float lampLight = 0.0;
        if(firefly){
            size *= 0.1;
            float3 lamp = float3(0.0, 0.0, 0.164);
            if(uHaloPass != 0){
                mpos = lamp;
                muv = float2((vi==1 || vi==2 || vi==4) ? 1.0 : -1.0,
                             (vi==2 || vi==4 || vi==5) ? 1.0 : -1.0);
            } else {
                float3 L = lamp - mpos;
                float d2 = dot(L,L);
                float incidence = abs(dot(mnor,L)) * rsqrt(d2 + 0.0001);
                lampLight = (0.18 + 0.82 * incidence) / (1.0 + 22.0*d2);
            }
        }

        // ===== #2605 器物破损分档(#12304风主): piece位移/缺失 =====
        // (器物家族独立逻辑; 完整mesh=6片切割拼接(CPU splitArtifactMesh),
        // pieceId编码在法线长度n×(1+piece*0.125), 此处解码还原)
        // dmg=emitter vfxB(与c2碎裂/b1q解冻同源)分档:
        //   [0,0.6)FS脏旧 | [0.6,0.8)piece0微位移(裂缝) |
        //   [0.8,0.99)piece0/1位移+缺失(缺1~2片) | ≥0.99 c2碎裂spawn 6片
        // 变瘪变体(易拉罐1/油桶6/足球8/网球9)走通用morph模块(vs_morph),
        // 不碎裂不切割 — 本块仅非morph变体
        // 器物判别=varParams哨兵user.y∈[100,164) — 导入模型(同behavior18)
        // 零匹配零影响
        if(type == 18u){
            uint tyArt = min((uint)typeF, 63u);          // 原始type id
            int tbArt = uTexBase((int)tyArt);
            if(tbArt >= 0){
                uint vvArt = (uint)clamp(texIdxF - (float)tbArt, 0.0, 255.0);
                float4 usrArt = varParams[tyArt * 1024u + vvArt * 4u + 3u];
                if(usrArt.y >= 100.0 && usrArt.y < 164.0){
                    // piece解码+法线还原(无条件: dmg=0时编码法线长度也须
                    // 还原单位, 否则TSB/光照错) — piece0=单位法线零开销
                    float nlenA = length(mnor);
                    int pieceA = (nlenA > 1.0625)
                               ? min(int(floor((nlenA - 1.0) * 8.0 + 0.5)), 5)
                               : 0;
                    if(nlenA > 1.0625){
                        mnor /= nlenA;
                        mnorTrue /= nlenA;
                    }
                    int emIdA = (int)pdF(base + 21);
                    float dmgA = 0.0;
                    if(emIdA >= 0 && emIdA < uEmitterWindCount)
                        dmgA = clamp(emitters[emIdA].velParams.y, 0.0, 1.0);
                    if(dmgA > 0.004 && dmgA < 0.999
                       && vvArt != 1u && vvArt != 6u && vvArt < 8u){
                        // piece位移/缺失(顶部片=piece0/1最先)
                        // #12366: 位移量×变体真实比例usrArt.w — mesh顶点
                        // 已烘焙kArtMeshScale, 单位域常量需随比例缩放
                        float3 dirA = float3(0.28, 1.0, 0.12) * 0.9199;
                        float artSc = max(usrArt.w, 0.05);
                        if(pieceA == 0){
                            mpos += dirA
                                  * smoothstep(0.60, 0.99, dmgA) * 0.045
                                  * artSc;
                            if(dmgA >= 0.80)
                                mpos = float3(0.0, 0.0, 0.0);   // 缺片1(塌缩零面积)
                        } else if(pieceA == 1){
                            mpos += dirA
                                  * smoothstep(0.80, 0.99, dmgA) * 0.035
                                  * artSc;
                            if(dmgA >= 0.90)
                                mpos = float3(0.0, 0.0, 0.0);   // 缺片2
                        }
                    }
                }
            }
        }

        // ===== 体积粒子: 单位盒仅作 raymarch 包围盒, 外观完全由物理驱动密度场 =====
        float splashW = pdF(base+23);
        float3 pVel = float3(pdF(base+4),pdF(base+5),pdF(base+6));
        float impactStr = shapeParam;
        float2 impactDir = float2(pdF(base+12), pdF(base+15)); // pitchVel, yawVel 复用为撞击方向
        float volExtX = 1.0; // 保存云雾ext.x供VS size补偿
        #include "type/vs_type17.hlsl"   // 泡泡(#2432): 风力椭球变形(需pVel, 在注入钩子前)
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
        // (#2549) 纸片形变已原生内联至本标记行之后(HLSL直接实现, 原papers.lua
        // 注入代码迁入); 本hook仍保留供鱼缸扩展(owner=fish)注入使用。
        // @LUA_INJECT:vs_type_deform
        if(type==3u && fvidx==0){
            float foldAng = newspaperFold(seed, seedN, uTime, uGlobalWind, length(pVel)) * paperFlatW;
            if(foldAng > 0.002){
                // ★v9对折几何修复(风主#8492): 真对折=两翼绕竖直折痕相向合拢 →
                // 位置z同向(两翼同侧向后窝, ∧形折痕朝相机突出), 与法线旋转严格
                // 一致, 折痕光影几何统一; x投影收窄+翼z深度=真3D折叠任意视角可辨
                float fsN = sin(foldAng), fcN = cos(foldAng);
                float mx = mpos.x;
                mpos.x = mx * fcN;
                mpos.z -= abs(mx) * fsN;
                float sgn = (mx >= 0.0) ? 1.0 : -1.0;
                mnor = normalize(float3(mnor.x * fcN + sgn * mnor.z * fsN,
                                        mnor.y,
                                        mnor.z * fcN - sgn * mnor.x * fsN));
                mnorTrue = normalize(float3(mnorTrue.x * fcN + sgn * mnorTrue.z * fsN,
                                            mnorTrue.y,
                                            mnorTrue.z * fcN - sgn * mnorTrue.x * fsN));
            }
            // v9: 不锁姿态: 对折形变叠加自然翻滚, per-particle相位差群体永不整齐划一
        }
        // === #1822→#2549 原生内联: type3纸片 出生/消失淡入淡出0.6s(风主#8503) ===
        // mesh整体均匀缩放(mpos×k ≡ size×k) — 出生0.6s从0.3倍平滑长到全尺寸,
        // 消亡最后0.6s缩回0.3倍; 全type3变体生效; 均匀缩放不改法线。
        if(type==3u){
            float ageSecF = (1.0 - vLifeRatio) * initLife;
            float remainSecF = vLifeRatio * initLife;
            float birthSF = smoothstep(0.0, 0.60, ageSecF);
            float deathSF = smoothstep(0.0, 0.60, remainSecF);
            mpos *= lerp(0.3, 1.0, birthSF * deathSF);
        }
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
            // 注入风drive倍率与物理CS一致 — 烟组变体×5, 云组(旧云雾)×2 (#2641合并)
            // (低风更快达到可见平流; 封顶clamp 0~1保持上限不变)
            // #2902风主令: 外部风(bN/aN)drive×风感度 — 与物理CS cloudAdvDrive
            // 同式(风感度全通道线性: 0=无平流, 1=基准, 2=加倍)
            float mulLoc = (type==11u || pdF(base+17) < 127.0) ? 2.0 : 5.0;
            float drv = clamp(length(emWind2) * wfLoc * mulLoc / 12.0, 0.0, 1.0);
            vWindDrv = max(drv, max(bN, aN) * clamp(wfLoc, 0.0, 2.0));
            // 注入风 + 外部风 + 全局风等效向量(面板风废除后云雾平流方向统一源)
            float2 wSum = emWind2 + uEnvWindExt + uGlobalWind;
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
                // (#2641)云雾并入烟雾 — 云组变体(sv0-4)=扁盒横向铺展; 烟组(sv5-9)=方形bbox
                int cloudSV = (int)clamp(texIdxF - ((type==11u) ? 112.0 : 122.0), 0.0, 9.0);
                #include "type/vs_smoke_size.hlsl"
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
    // (#2772) 静态mesh域(beh17/18)非sceneModel类型(器物家族#2605等程序化
    // mesh)继续本管线 — 导入3D模型(m2p/查看器注入, TypeMeta.sceneModel)
    // 已分流gpu_scene统一管线渲染, mesh库空(nv=0)早期离屏剔除不达此处。
    uint bDomMP = uBehaviorAlias(min((uint)ti, 63u));
    bool meshDom17 = (bDomMP == 17u || bDomMP == 18u);
    if(flakeBB){
        // billboard: 跳过3D roll/pitch(翻滚会让quad侧对镜头变斜线),
        // 改屏幕平面内自旋(Rz) — CS积分的roll速率即flake飘落打转, 恒面向相机。
        float caB=cos(roll),saB=sin(roll);
        rp=float3(caB*mpos.x-saB*mpos.y, saB*mpos.x+caB*mpos.y, mpos.z);
        rn=float3(0.0,0.0,1.0);
        rnr=rn;
        rtan=float3(caB,saB,0.0);
        rbit=float3(-saB,caB,0.0);
    } else if(meshDom17){
        float yaw17 = pdF(base+24);   // extra2.x = fx1 = 轨道 yaw(弧度)
        float pit17 = pdF(base+25);   // extra2.y = fx2 = 轨道 pitch(弧度)
        float cy17=cos(yaw17), sy17=sin(yaw17);
        float cp17=cos(pit17), sp17=sin(pit17);
        float3x3 mx17=float3x3(1,0,0, 0,cp17,-sp17, 0,sp17,cp17);  // Rx(pitch) ≡GLSL
        float3x3 my17=float3x3(cy17,0,sy17, 0,1,0, -sy17,0,cy17);  // Ry(yaw) ≡GLSL
        // #2990 roll(=rotation.x)末位屏幕面旋转: 浮体随波侧倾/坠落打转可见
        // (旧链只吃yaw/pitch, roll积分空转=物体永不侧倾, 漂浮观感根因之一)
        rp=mul(mul(mul(mpos,mx17),my17),mz); rn=mul(mul(mul(mnor,mx17),my17),mz);
        rnr=mul(mul(mul(mnorTrue,mx17),my17),mz);
        // #2662: 数值UV切线基(退化回退X/Y=原行为) — 结构化法线对齐
        rtan = mul(mul(mul(lTan,mx17),my17),mz);
        rbit = mul(mul(mul(lBit,mx17),my17),mz);
    } else {
        rp=mul(mul(mpos,mx),mz); rn=mul(mul(mnor,mx),mz); rnr=mul(mul(mnorTrue,mx),mz);  // GL: M*v (column-major)
        rtan=mul(mul(lTan,mx),mz);
        rbit=mul(mul(lBit,mx),mz);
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
    #include "type/vs_insect_b.hlsl"

    // === 飞鸟真3D航向 (与鱼/昆虫同构): 头≡3D速度方向 ===
    // 语义: yaw(CS角度平滑, angVel.w)对齐水平速度 atan(-vx,-vz);
    //       pitch(CS pitchEMA状态机, extra2.z编码)对齐垂直速度 → 头≡3D速度
    //       (构造性无倒飞; 俯仰经τEMA惯性平滑, 非瞬时跟随)。
    // 视角滑条(camPitch)在Step3自然旋转mesh: 俯视看背/平视正侧影/仰视看腹,
    // 与鱼/昆虫渲染语义统一 — 鸟在3D空间的姿态随飞行方向真实变化。
    // 变换顺序: 先Pitch(局部俯仰)后Yaw(世界转向) — 与昆虫/鱼heading一致
    // (先Yaw后Pitch时yaw后头的Y/Z=0, Rx不再产生Y偏移→头部不会朝上)。
    #include "type/vs_bird_b.hlsl"

    // 鱼头对齐速度. mesh姿态=世界heading: 速度先经Rx(−锚角)常量旋入
    // mesh水平系(Y=体轴竖直), mesh终角仍Rx(θ) → 头≡世界速度, 游动/姿态不读
    // 实时θ(纯相机: 顶点与pos同view刚体变换)。
    #include "type/vs_fish_b.hlsl"
    //   (世界heading, 锚系恒定量), 再Rx(θ)=Rx(camEffAng)·body_world — 与pos环绕
    //   Rx(camEffAng=θ−anchor)严格同view刚体变换(纯相机语义, 恒等式:
    //   θ = camEffAng + anchor)。游向≡体轴, 任意视角刚体一致。
    // 原理: 绕X轴旋转矩阵 Rx(ang)作用于Y/Z分量:
    //   y' = y*cos - z*sin, z' = y*sin + z*cos
    //   俯视(+90°): +Y(背/翅法线)→+Z(朝相机) → 看到背部; 仰视(-90°)看到腹部
    // 正确性: rp/rn/rtan/rbit全部用同一旋转矩阵, 保持空间一致性
    // flake billboard 跳过camPitch — quad恒面向相机(俯/仰视角下仍正对镜头)
    // mesh视图角: 默认=camPitchAng; 静态mesh域(17泡泡/18自注册模型)=0正对屏幕 —
    // 正交投影(persp=1)语义=mesh投影位置/尺寸严格等于世界坐标:
    // 旋转mesh会使投影尺寸≠size(立方体转24°垂直投影2.63×size>2×size
    // =相邻方块重叠), 破坏"钉平面"契约。面间明暗由FS光照/注入承担
    float meshViewAng = camPitchAng;
    if(uBehaviorAlias(min((uint)ti, 63u)) == 17u
       || uBehaviorAlias(min((uint)ti, 63u)) == 18u) meshViewAng = 0.0;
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
    // #3113 类型分支特化: 互斥同目标赋值链改else-if(命中即跳过后续比较,
    // uber残量类型平均省~半数比较; FORCE_TYPE宿主侧全部编译期折叠不受影响)
    if(type==7u){
        if(splashW >= 1.5) sizeMul = 1.2;       // 同独立水波
        else if(splashW >= 0.5) sizeMul = 0.345; // 同独立水花(缩小后)
        else sizeMul = 1.15;
    }
    else if(type==9u) sizeMul = 1.35;
    else if(type==10u) sizeMul = 1.55;
    else if(type==11u || (type==12u && texIdxF < 127.0)){
        // 云组变体(旧云雾): 补偿 volCloudCore 可见半径 (~0.58) 和 ext.x
        // 目标: 可见云宽 = 2 * paramSize
        // 可见全宽 ≈ 0.58 * volExtX * size = 2 * paramSize → sizeMul = 2/(0.58*volExtX)
        sizeMul = 2.0 / (0.58 * volExtX);
    }
    else if(type==12u && texIdxF >= 127.0){
        // 烟组变体(旧烟雾): 统一按云雾基准补偿(ext=1.0), per-variant宽窄由volCloudCore scl控制
        // 对齐云雾补偿结构 2/(0.58*ext.x) — 烟组等轴ext=smkFat,
        // 物理侧尺寸已按发射基准×1.35二次有界化 → 口径与云雾同构, 成本对齐。
        // ×(1.7/1.35): 满龄可见口径锚定「基准×1.7」(云组语义是基准×2)。
        // 固定位置烟雾10团垂直链堆叠在~300px范围内(升速42px/s×8s), quad宽
        // ~2900px时每像素5-6层×STEPS次raymarch → 25ms尖峰触发aq降级链
        // (阴影开关+特效档切换=用户看到的"每几秒闪现横条")。口径×0.85
        // → 峰值~15ms进入60fps预算, aq静止, 横条消失。视觉上烟团略收敛,
        // 与云雾同密度观感。
        sizeMul = (1.7 / (0.58 * max(volExtX, 0.1))) * (1.0 / 1.35);
    }
    else if(type==14u) sizeMul = 0.345;
    else if(type==15u) sizeMul = 1.2;
    else if(type==2u) sizeMul = 2.5;   // #2657风主令: 轻飘物渲染倍率×5减半(#2594口径) — 面板大小参数不变
    // #2657风主令: 轻飘物三种气球(家族v6-8=vTexIdx 28..30, 同balloonDom判定源)再×1.5
    if(type==2u && texIdxF >= 28.0 && texIdxF <= 30.0) sizeMul *= 1.5;
    // #3895风主令: 蒲公英/蒲公英2/萝藦(家族v0-2=vTexIdx 22..24)尺寸减半
    if(type==2u && texIdxF >= 22.0 && texIdxF <= 24.0) sizeMul *= 0.5;
    #include "type/vs_fish_c.hlsl"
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
        else if(type==11u || (type==12u && texIdxF < 127.0)) cap=2500.0;  // 云组(旧云雾)
        // 烟组 cap 1600 — 固定位置烟雾10团垂直链完全重叠,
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
        if(uHaloPass != 0 && type == 16u){
            int isvH = clamp((int)texIdxF - 148, 0, 9);
            if(firefly){
                rpHalo.xy += muv * 1.65 * (uHaloPass == 2 ? 2.0 : 1.0);
            } else if(isvH >= 8){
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
        // 静态mesh域(17泡泡/18自注册模型): 正交投影 — 位置/尺寸严格等于
        // 世界坐标(钉平面语义)
        if(uBehaviorAlias(min((uint)ti, 63u)) == 17u
           || uBehaviorAlias(min((uint)ti, 63u)) == 18u){
            persp = 1.0;
            vNearFade = 1.0;
        }
        float2 screenPos = worldPos.xy * persp;
        // ── 海洋3D水下判定 v2 (#9888 坐标对齐): 粒子在对齐海洋世界的3D
        //    高度坐标 y (按特性约束的运动空间, oceanTypeHeight) vs 波面
        //    (y=0±waveH 软过渡) — 鱼群恒水下折射层, 空中实体恒水上直绘层。
        //    #2412 浮力物体(register_type{density}>0)按**实际屏幕位置** vs
        //    该深度水线判定(cs oceanSurfPx 同式) — 沉浮穿越水面时折射层
        //    连续过渡(半浸没带=波高张角软过渡); 其他类型保持固定高度域。
        if (uOceanAlignA.x > 0.5) {
            float yW = oceanTypeHeight(type, uBehaviorAlias(min((uint)ti, 63u)));
            vUnder = 1.0 - smoothstep(-uOceanAlignB.w, uOceanAlignB.w, yW);
            float densV = uTypeDensity(min((uint)ti, 63u));
            if (densV > 0.0 && uBehaviorAlias(min((uint)ti, 63u)) != 6u) {
                // #12353/#12355 半沉半浮 v2: 逐顶点水线剖分+**局部波面高程**
                // — diff=顶点角−静水线角−该顶点处FFT波面高程角(surf图1tap)。
                // 浮体骑在波面上, 其水线=局部波面: 波峰过顶→没入折射层,
                // 波谷托底→整体直绘, 随波自然起伏。旧v1两处缺陷:
                // ①中心恒定值+波峰路径max×1.25遮挡项 → 漂浮母体(中心贴水线)
                //   整体vUnder≈1全没入折射层(#12353"完全显示在海洋下面");
                // ②小物体(碎片)整体落在±0.8H/dMV软带内 → vUnder≈0.5幽灵
                //   半透且随波峰max项在浮/没间整体跳变(#12355"碎片完全显示
                //   在水面上层"观感) — 现改3px锐带+局部高程, 水线切过mesh。
                // 深度dMV用粒子中心(顶点共享同深度, 视角遮挡属物体级)。
                float2 iuvV = worldPos.xy * uOceanAlignC.xy + uOceanAlignC.zw;
                float pitchP = atan((uOceanAlignB.x - iuvV.y) * 2.0
                                    * tan(max(uOceanAlignB.y, 1e-4) * 0.5));
                float cPxV = max(uOceanAlignA.w, 1.0);
                float dMV = max(uOceanAlignA.z
                                * max(cPxV - pos.z, cPxV * 0.08), 1e-3);
                float pitchC = asin(clamp(-uOceanAlignA.y / dMV,
                                          -0.9995, 0.9995));
                float4 svV = uOceanSurfV.SampleLevel(s0,
                               clamp(iuvV, 0.001, 0.999), 0.0);
                float angLoc = (svV.w >= 0.0)
                    ? asin(clamp(svV.r / dMV, -0.5, 0.5)) : 0.0;
                float angBv = max(3.0 / dMV, 1e-4);   // 3px软边
                vUnder = 1.0 - smoothstep(-angBv, angBv,
                                          pitchP - pitchC - angLoc);
                // #2990 水线接触: 顶点↔局部波面有符号px距离(+水上/−吃水; 角差×
                // RT高/fovV, 与 oceanSurfPx 的 v↔yPx 换算同源) + 泡沫噪声域
                // (水域UV)/带宽/强度 (静水少沫, 浪高增强)。
                float pxPerRad = uScreenSize.y
                    / max(2.0 * tan(max(uOceanAlignB.y, 1e-4) * 0.5)
                          * max(cos(pitchC) * cos(pitchC), 1e-4), 1e-4);
                vFloat = float4((pitchP - pitchC - angLoc) * pxPerRad,
                                iuvV.x, iuvV.y,
                                clamp(size * screenScale * 0.20, 2.5, 36.0));
                // .xy=泡沫平流偏移(uv域) .z=强度(波高联动) .w=清澈度(CPU复用B.z槽)。
                vFloatX = float4(uRippleC.xy * uTime * 0.03,
                                 saturate(uOceanAlignB.w * 3.5 + 0.25),
                                 uOceanAlignB.z);
            }
        } else {
            vUnder = 0.0;
        }
        // #12295/#12304 摆放模式静物豁免: pin粒子(emitShift.z>0.5, b1q同源)
        // 恒直绘层 — 静物是用户放在图片2D位置的物体(3D深度=场景深度),
        // 不受海洋水下折射层/波峰遮挡影响。否则图片中心水域位置放置的
        // 静物vUnder=1写折射层, 深水处alpha衰减→主层不可见=风主实测
        // "w2.jpg添加器物粒子完全无显示"根因(叶/纸/导入模型同族受益)。
        // #2617 域门(同CPU placeTy/b1q): emitShift.z被流光(4)复用为亮度
        // vfxD(默认0.9>0.5), 仅摆放域(bev∈[0,3]∪[18,∞))才豁免。
        {
            int emIdUV = (int)pdF(base + 21);
            if (emIdUV >= 0 && emIdUV < uEmitterWindCount
                && (type <= 3u || type >= 18u)
                && emitters[emIdUV].emitShift.z > 0.5) {
                vUnder = 0.0;
                vFloat.w = 0.0;   // #2990 静物摆放不参与水线泡沫
            }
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
        // GL NDC z∈[-1,1]；D3D 裁剪 z∈[0,1]。负值被近平面裁掉=壳体正面消失、内腔露出。
        float zDxM = zNdcM * 0.5 + 0.5;
        o.pos = float4(screenPos / (uScreenSize * 0.5), zDxM, 1.0);
        if(uHaloPass == 2) o.pos.xy = o.pos.xy * uLightNdc.xy + uLightNdc.zw;
        // #2566 阴影caster(-4): 输出光空间裁剪坐标(worldPos=世界px域3D位,
        // beh17/18恒persp=1 → worldPos未被透视除污染; 行主序uShadowVP×列向量)
        if (uCurrentType == -4) {
            float4x4 svpS = float4x4(uShadowVP0, uShadowVP1, uShadowVP2, uShadowVP3);
            o.pos = mul(svpS, float4(worldPos, 1.0));
        }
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
    }else if((type==12u && vTexIdx < 127.0)){
        // (#2641)烟雾云组变体(白云/乌云/蒸气/雾气/毒气)=旧云雾: 经典色洁白
        // (meshClassicRGB(12)是暖灰烟色, 会把云组染暗)
        vColor=float4(1.0,1.0,1.0,alpha);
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
 else if(type==12u)sat=(vTexIdx<127.0)?0.04:0.08;else if(type==13u)sat=0.95; // 云组=旧云雾0.04
 else if(type==14u||type==15u)sat=0.45;
 else if(type==16u)sat=0.80;
 if(satOverride > 0.001) sat = satOverride;
 // 云雾: L=1 时 HSL 无色相; 有饱和度时压低 L 让自定义色可见
 float litUse=lit;
 if((type==11u||type==12u) && sat>0.04) litUse=min(lit, 0.78);
 vColor=float4(hsl2rgb(glMod(hue,360.0)/360.0,litUse,sat)*(1.0+litUse*0.35),alpha);
}
// 彩纸屑保留逐片随机色；条、带仅在随机模型下换色。指定色不混入底图色相。
if(type==3u && vTexIdx>=38 && vTexIdx<=40){
    if(vAtlasColor==0){
        vAtlasColor=2;
    }else if(vTexIdx==38 || (emIdC>=0 && emIdC<uEmitterWindCount && emitters[emIdC].extraParams.z<=0.5)){
        vColor.rgb=hsl2rgb(frac(seed * 0.0457),0.55,0.84);
        vAtlasColor=2;
    }
}
// 查看器纯色材质：extra2.w>0.5 时 extra2.z 是 RGB8。反照率走 vColor，vAtlasColor=2。
// #2515: 静态mesh域双判(17泡泡/18自注册模型) — c71530b40加Bubble后 beh17→18
// 漂移曾漏同步本行, 查看器模型(vColor RGB8直传)失效→灰黑
if ((type == 17u || type == 18u) && pdF(base + 27) > 0.5) {
    uint ip = (uint)(pdF(base + 26) + 0.5);
    vColor.rgb = float3(float(ip & 255u), float((ip >> 8) & 255u), float((ip >> 16) & 255u)) / 255.0;
    vAtlasColor = 2;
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
float rimB=1.0-max(0.0,dot(rn,float3(0,0,1)));   // #3113 pow(x,2)→x*x
vRim=rimB*rimB;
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
  if(type==4u)blinkFreq=3.0;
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
  if(firefly){
      // 快亮慢熄；负值区分普通甲虫的全身辉光，vGlow存反射照度。
      float cycle = frac(uTime * lampHz + seedN);
      float pulse = smoothstep(0.0,0.12,cycle) * (1.0-smoothstep(0.16,0.65,cycle));
      vBlink = -(lampHz > 0.0 ? lerp(0.055,1.0,pulse) : 1.0);
      vGlow = -lampLight;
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
    o.vFloat=vFloat; o.vFloatX=vFloatX;   // #2990 浮体水线接触
    return o;
}




