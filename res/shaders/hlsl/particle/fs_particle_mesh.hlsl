// ============================================================================
// fs_particle_mesh.hlsl — 粒子 mesh pass 像素着色器 (DX11 移植自
// res/shaders/glsl/particle/fs_particle_mesh.glsl, 公式/常量/注释逐段忠实保留)
//
// 寄存器绑定 (docs/dx11-glsl2hlsl-spec.md 表2A/2C):
//   t32 uTextureAtlas  Texture2DArray (分页atlas, 层=页号)
//   t33 uSceneTex      Texture2D 场景背景
//   t34 uAtmosMask     Texture2D 天气mask
//   t36 uPerlinNormalTex Texture2D 预生成Perlin法线(256x256 RGBA)
//   t37 uRippleHF      Texture2D GL水波sim纹理 RG32F (域=全FBO [0,1]² v向上)
//   t14 uAtlasPages    StructuredBuffer<int> 槽→页号 (GL std430 SSBO binding14)
//   t22 uSlotNormal    StructuredBuffer<int> [512] 槽→器物法线槽 (#2662;
//                     -1=无; vType==18器物域pbrShadeMesh消费, 与albedo同uv布局)
//   b2  本文件松散 uniform 参数块 (等价 C++ struct 见下方注释)
//   s0  linear + clamp
//
// 等价 C++ struct (particle_dx11_bindings.h 收录; 两侧布局逐字段一致):
//   struct alignas(16) ParticleMeshFS {
//       float uTypeVfx[64][4];        // per-type A/B/C/D (含type16昆虫; [64]动态类型)
//       float uTypeLight[64][4];      // [lightDirRoll, lightDirPitch, lightDirStr, envAmbientCoef]
//       float uTypeAniso[64][4];      // [anisoR, anisoG, anisoB, anisoStrength]
//       float uTypeNormalWind[64][4]; // [normalMapEnabled(0/1), normalStrength, breezeScale, airwaveScale]
//       float uAtlasUVs[512][4];      // 512槽位
//       float uAniso[4];              // 各向异性 (xyz=颜色, w=强度, 0=关)
//       float uImgRect[4];            // FBO 像素: left, bottom, width, height
//       float uRippleB[4];            // [水波透视vfxE, perturbance, 0, 0]
//       float uRippleC[4];            // [windDirX, windDirY, windAmp, 0]
//       float uRippleD[4];            // [turbAmp, windPhase, turbPhase, gustAmp]
//       float uRippleE[4];            // [0, 0, active, 0]
//       float uLightDir[4];           // xyz=roll°,pitch°,强度 w=pad        (reg 774)
//       float uEnvAmbient[4];         // xyz=环境光色 w=pad                  (reg 775)
//       float uEnvAmbientCoef_[4];    // x=环境光系数 yzw=pad                (reg 776)
//       float uWeatherLight[4];       // xyz=昼夜/天气光照色 w=pad           (reg 777)
//       float uLtGlow[4];             // xyz=(#2919)闪电槽退役占位 w=pad      (reg 778)
//       float uScreenSize_[4];        // xy=RT尺寸 z=uTime w=pad             (reg 779)
//       float uAtmosCenterDisp[4];    // xy=uAtmosCenter zw=uAtmosDisp       (reg 780)
//       float uAtmosCosSin_[4];       // xy=cos/sin zw=(z=uNormalStrength,w=pad) (reg 781)
//       int   uInt0[4];               // uAtlasCount,uSceneUVMode,uHasScene,uAtmosMode (reg 782)
//       int   uInt1[4];               // uMaskUvLocal,uUseNormalMap,uHaloPass,uPaperDepthPass (reg 783)
//       int   uInt2[4];               // x=uDynTexBase yzw=pad               (reg 784)
//       int   uTexBaseArr[16][4];     // 64 int 每类型贴图基址 (reg 785-800)
//   };
// ============================================================================
#include "hlsl/common/noise.hlsl"       // hash33/perlin3D/fbm3/fbm3Rot
#include "hlsl/common/wind_ripple.hlsl" // windRippleVec (鱼群风生微波折射)
#include "hlsl/common/pbr_core.hlsl"    // PbrCoreCtx/pbrShadeCore/schlickF/rgb2hsv/hsv2rgb
#include "hlsl/common/snow.hlsl"        // snowFold60/snowHexR/snowSoft/snowSeg/snowDendriteArms

Texture2DArray  uTextureAtlas   : register(t32);
Texture2D       uSceneTex       : register(t33);
Texture2D       uAtmosMask      : register(t34);
Texture2D       uPerlinNormalTex: register(t36);
Texture2D       uRippleHF       : register(t37);
StructuredBuffer<int> uAtlasPages : register(t14);
StructuredBuffer<int> uSlotNormal : register(t22);   // #2662 槽→器物法线槽
SamplerState s0 : register(s0);
// #2566: 阴影图PCF点采样 (s1=point+clamp, render侧samplers[kSmpPointClamp];
//      IBL cubemap t45/深度图t46在pbr_core.hlsl声明)
SamplerState s1 : register(s1);

cbuffer ParticleMeshFS : register(b2)
{
    float4 uTypeVfx[64];        // 含type16昆虫; [64]动态类型
    float4 uTypeLight[64];      // [lightDirRoll, lightDirPitch, lightDirStr, envAmbientCoef]
    float4 uTypeAniso[64];      // [anisoR, anisoG, anisoB, anisoStrength]
    float4 uTypeNormalWind[64]; // [normalMapEnabled(0/1), normalStrength, breezeScale, airwaveScale]
    float4 uAtlasUVs[512];      // 512槽位
    float4 uAniso;              // 各向异性 (xyz=颜色, w=强度, 0=关)
    float4 uImgRect;            // FBO 像素: left, bottom, width, height (gl_FragCoord 空间)
    float4 uRippleB;            // [水波透视vfxE, perturbance, 0, 0]
    float4 uRippleC;            // [windDirX, windDirY, windAmp, 0] (风生微波同源)
    float4 uRippleD;            // [turbAmp, windPhase, turbPhase, gustAmp]
    float4 uRippleE;            // [0, 0, active, 0]
    float3 uLightDir; float _p0;      // reg 774: x=roll角(0-360), y=pitch角(0-360), z=强度(0=无,1=默认,2=强)
    float3 uEnvAmbient; float _p1;    // reg 775: 全局环境光颜色(图片平均色)
    float  uEnvAmbientCoef; float3 _p2; // reg 776: 环境光系数(0~2, 用户控制)
    float3 uWeatherLight; float _p3;  // reg 777: 昼夜/天气光照色 (#10077)
    float3 uLtGlow; float _p4;        // reg 778: (#2919)闪电槽退役→无消费者, 占位维持cbuffer偏移
    float2 uScreenSize; float uTime; float _p5; // reg 779
    float2 uAtmosCenter; float2 uAtmosDisp;     // reg 780
    float2 uAtmosCosSin; float uNormalStrength; float _p6; // reg 781
    int uAtlasCount; int uSceneUVMode; int uHasScene; int uAtmosMode;             // reg 782
    int uMaskUvLocal; int uUseNormalMap; int uHaloPass; int uPaperDepthPass;      // reg 783
    int uDynTexBase; int3 _p7;                                                    // reg 784
    int4 uTexBaseArr[16];       // reg 785-800: GLSL uniform int uTexBase[64] 按4/reg打包(规范2C)
    // ---- #2566 模型IBL/方向光阴影 (reg 801-807; C++镜像=bindings尾部同序) ----
    float4 uModelIbl;           // reg 801: [iblOn, iblStrength, -, -]
    float4 uShadowCtl;          // reg 802: [shadowOn, shadowStrength, camDist, -]
    float4 uShadowVP0;          // reg 803: 光空间VP行主序 行0 (与VS b1同值)
    float4 uShadowVP1;          // reg 804: 行1
    float4 uShadowVP2;          // reg 805: 行2
    float4 uShadowVP3;          // reg 806: 行3
    float4 uSunOverride;        // reg 807: [视图空间太阳方向xyz, 启用>0.5]
};
// 同名访问函数保持 GLSL uTexBase[i] 语义
int uTexBase(int i){ return uTexBaseArr[(i) >> 2][(i) & 3]; }

// GLSL mod(a,b) → (a - b*floor(a/b)) (fmod 截断语义负数不同, 必须用左式 — 规范§4)
float glMod(float a, float b){ return a - b * floor(a / b); }
float2 glMod2(float2 a, float b){ return a - b * floor(a / b); }
float3 glMod3(float3 a, float b){ return a - b * floor(a / b); }

// PS 输入 (与 vs_particle_mesh.hlsl 的 PsoOut 逐字段一致; flat→nointerpolation)
struct PsoIn {
    float4 pos : SV_POSITION;
    float2 vUV : TEXCOORD0;
    float4 vColor : TEXCOORD1;
    nointerpolation int vTexIdx : TEXCOORD2;
    float vLifeRatio : TEXCOORD3;
    float vGlow : TEXCOORD4;
    float vLight : TEXCOORD5;
    float vRim : TEXCOORD6;
    float vBlink : TEXCOORD7;
    float vNearFade : TEXCOORD8;                 // 接近镜头淡出因子
    nointerpolation uint vType : TEXCOORD9;
    nointerpolation int vAtlasColor : TEXCOORD10;
    float3 vLocalPos : TEXCOORD11;
    float3 vNormalVS : TEXCOORD12;               // 顶点法线(视图空间)
    float3 vNormalTrueVS : TEXCOORD13;           // 真实几何法线(盘面钳制前快照) — 软件背面剔除用
    float3 vTangentVS : TEXCOORD14;              // 切线(视图空间)
    float3 vBitangentVS : TEXCOORD15;            // 副切线(视图空间)
    float vSplash : TEXCOORD16;
    float3 vVel : TEXCOORD17;
    float vSeed : TEXCOORD18;
    float vFishFin : TEXCOORD19;                 // VS静止位姿鳍标, 插值>0.45视为鳍
    float vAge : TEXCOORD20;
    float vInitLife : TEXCOORD21;
    float2 vImpact : TEXCOORD22;
    float vImpactStr : TEXCOORD23;
    nointerpolation float4 vEmLight : TEXCOORD24;// [lightDirRoll, lightDirPitch, lightDirStr, envAmbientCoef]
    nointerpolation float vCamPitch : TEXCOORD25;// 视角俯仰角(弧度) — fsLightDir光源世界固定用
    nointerpolation float4 vEmAniso : TEXCOORD26;// [anisoR, anisoG, anisoB, anisoStrength]
    nointerpolation float4 vEmNormal : TEXCOORD27;// [normalMapOn, normalStrength, breezeScale, airwaveScale]
    nointerpolation float vWindDrv : TEXCOORD28; // 本粒子emitter的drive(0~1)
    nointerpolation float2 vWindDir : TEXCOORD29;// 合成风向单位向量(X右 Y上)
    float3 vMeshPos : TEXCOORD30;                // 模型绑定空间位置(roll/pitch前) — 红锦鲤3D眼绘制用
    float vUnder : TEXCOORD31;
    float4 vFloat : TEXCOORD32;   // #2990 水线: x=有符号px距离(+水上/−吃水) yz=水域UV w=泡沫带宽px
    float4 vFloatX : TEXCOORD33;  // #2990 泡沫平流.xy + z=强度(波高联动)
};

// varying 以 static 全局展开 (等价 GLSL 全局 in; 每线程私有, PSMain 入口赋值)
static float2 vUV; static float4 vColor; static int vTexIdx;
static float vLifeRatio; static float vGlow; static float vLight; static float vRim;
static float vBlink;
static float vNearFade;   // 接近镜头淡出因子
static uint vType;
static int vAtlasColor;
static float3 vLocalPos;
static float3 vNormalVS;     // 顶点法线(视图空间)
static float3 vNormalTrueVS; // 真实几何法线(盘面钳制前快照) — 软件背面剔除用
static float3 vTangentVS;    // 切线(视图空间)
static float3 vBitangentVS;  // 副切线(视图空间)
static float vSplash;
static float3 vVel;
static float vSeed;
static float vFishFin;     // VS静止位姿鳍标, 插值>0.45视为鳍
static float3 vMeshPos;    // 模型绑定空间位置(roll/pitch前) — 红锦鲤3D眼绘制用
static float vAge;
static float vInitLife;
static float2 vImpact;
static float vImpactStr;
// 昆虫per-emitter光照/各向异性/法线参数 (来自VS, 按粒子发射器索引)
static float4 vEmLight;
static float4 vEmAniso;
static float vCamPitch;   // 视角俯仰角(弧度) — fsLightDir光源世界固定用
static float4 vEmNormal;
// 云雾/烟雾 per-emitter 风致平流 (来自VS, 按粒子发射器索引)
static float vWindDrv;   // 本粒子emitter的drive(0~1)
static float2 vWindDir;   // 合成风向单位向量(X右 Y上)
static float vUnder;
static float4 vFloat;    // #2990 浮体水线: x=像素↔局部波面有符号px(+水上/−吃水) yz=水域UV w=带宽px
static float4 vFloatX;   // #2990 泡沫平流偏移.xy(uv域) + z=强度(波高联动)
static float4 gl_FragCoord;   // = i.pos (像素中心 (x+0.5,y+0.5), 与GL一致)
static bool  gl_FrontFacing;  // = SV_IsFrontFace

// ── 海洋分层输出 (#9888 MRT): 水上层(直绘) + 水下层(海洋折射源) ──
// 预乘色按水下权重分写两附件 (各自 over 混合, 数学与单层严格一致);
// 非海洋模式 vUnder≡0 → 水下层恒0, 水上层=旧单层字节等效。
// GLSL fragColor/fragUnder 局部输出变量 → inout 参数(早退return语义一致)
// do-while(0)保证宏在 if(...) fragSet(a); else fragSet(b); 语法下为单条语句
// #2990 锐利水线剖分: 浮体(vFloat.w>0)用**片元级**有符号波面距离 vFloat.x
// (vs 逐顶点线性插值的几何量, 视角正确) 做 ±1.5px smoothstep 阶梯 —
// 旧版用 clamp(vUnder)(**逐顶点 smoothstep 后再插值**)在低面数竖长物体
// (瓶子/木箱)上是跨整个船体高度的软渐变: t14/t5 双层占用带=全物体高
// → 海洋接触沫判据(吃水段∧上方水上段)在整个渐变带上恒非零 → 沫涂满
// 船体下半身 = "3D模型边框"形态(风主#15202-23:14)。锐化后水线±1.5px,
// t14 剪影下缘=真水线, 接触沫带宽回到设计值(水线下0~12px)。
#define fragSet(c) do { float u_fs; \
    if (vFloat.w > 0.0) u_fs = 1.0 - smoothstep(-1.5, 1.5, vFloat.x); \
    else u_fs = clamp(vUnder, 0.0, 1.0); \
    fragColor = float4((c).rgb * (1.0 - u_fs), (c).a * (1.0 - u_fs)); \
    fragUnder = float4((c).rgb * u_fs, (c).a * u_fs); } while(0)

float3 fshsl(float h,float l,float s){
 float C=(1.0-abs(2.0*l-1.0))*s,X=C*(1.0-abs(glMod(h*6.0,2.0)-1.0)),M=l-C*0.5;
 float3 rgb;
 if(h<1.0/6.0)rgb=float3(C,X,0);else if(h<2.0/6.0)rgb=float3(X,C,0);
 else if(h<3.0/6.0)rgb=float3(0,C,X);else if(h<4.0/6.0)rgb=float3(0,X,C);
 else if(h<5.0/6.0)rgb=float3(X,0,C);else rgb=float3(C,0,X);
 return rgb+M;
}

// === Worley 2D noise (GPU程序化纹理: 鳞片/斑点/细胞结构) ===
// 返回 vec2(F1, F2): F1=最近特征点距离, F2=第二近
float3 worleyPermute(float3 x){ float3 v=(34.0*x+1.0)*x; return glMod3(v, 289.0); }
float2 worley2D(float2 P, float jitter){
  float K=0.142857142857, Ko=0.428571428571;
  float2 Pi=glMod2(floor(P),289.0);
  float2 Pf=frac(P);
  float3 oi=float3(-1.0,0.0,1.0);
  float3 of=float3(-0.5,0.5,1.5);
  float3 px=worleyPermute(Pi.x+oi);
  float3 p=worleyPermute(px.x+Pi.y+oi);
  float3 ox=frac(p*K)-Ko; float3 oy=glMod3(floor(p*K),7.0)*K-Ko;
  float3 dx=Pf.x+0.5+jitter*ox; float3 dy=Pf.y-of+jitter*oy;
  float3 d1=dx*dx+dy*dy;
  p=worleyPermute(px.y+Pi.y+oi);
  ox=frac(p*K)-Ko; oy=glMod3(floor(p*K),7.0)*K-Ko;
  dx=Pf.x-0.5+jitter*ox; dy=Pf.y-of+jitter*oy;
  float3 d2=dx*dx+dy*dy;
  p=worleyPermute(px.z+Pi.y+oi);
  ox=frac(p*K)-Ko; oy=glMod3(floor(p*K),7.0)*K-Ko;
  dx=Pf.x-1.5+jitter*ox; dy=Pf.y-of+jitter*oy;
  float3 d3=dx*dx+dy*dy;
  float3 d1a=min(d1,d2); d2=max(d1,d2);
  d2=min(d2,d3); d1=min(d1a,d2); d2=max(d1a,d2);
  d1.xy=(d1.x<d1.y)?d1.xy:d1.yx;
  d1.xz=(d1.x<d1.z)?d1.xz:d1.zx;
  d1.yz=min(d1.yz,d2.yz); d1.y=min(d1.y,d1.z); d1.y=min(d1.y,d2.x);
  return sqrt(d1.xy);
}

// === Worley 3D noise (体积噪声: 烟雾/云层扰动) ===
float2 worley3D(float3 P, float jitter){
  float K=0.142857142857, Ko=0.428571428571;
  float K2=0.020408163265306, Kz=0.166666666667, Kzo=0.416666666667;
  float3 Pi=glMod3(floor(P),289.0);
  float3 Pf=frac(P)-0.5;
  float3 Pfx=Pf.x+float3(1.0,0.0,-1.0);
  float3 Pfy=Pf.y+float3(1.0,0.0,-1.0);
  float3 Pfz=Pf.z+float3(1.0,0.0,-1.0);
  float3 p=worleyPermute(Pi.x+float3(-1.0,0.0,1.0));
  float3 p1=worleyPermute(p+Pi.y-1.0); float3 p2=worleyPermute(p+Pi.y);
  float3 p3=worleyPermute(p+Pi.y+1.0);
  float3 p11=worleyPermute(p1+Pi.z-1.0); float3 p12=worleyPermute(p1+Pi.z);
  float3 p13=worleyPermute(p1+Pi.z+1.0);
  float3 p21=worleyPermute(p2+Pi.z-1.0); float3 p22=worleyPermute(p2+Pi.z);
  float3 p23=worleyPermute(p2+Pi.z+1.0);
  float3 p31=worleyPermute(p3+Pi.z-1.0); float3 p32=worleyPermute(p3+Pi.z);
  float3 p33=worleyPermute(p3+Pi.z+1.0);
  float3 ox11=frac(p11*K)-Ko; float3 oy11=glMod3(floor(p11*K),7.0)*K-Ko; float3 oz11=floor(p11*K2)*Kz-Kzo;
  float3 ox12=frac(p12*K)-Ko; float3 oy12=glMod3(floor(p12*K),7.0)*K-Ko; float3 oz12=floor(p12*K2)*Kz-Kzo;
  float3 ox13=frac(p13*K)-Ko; float3 oy13=glMod3(floor(p13*K),7.0)*K-Ko; float3 oz13=floor(p13*K2)*Kz-Kzo;
  float3 ox21=frac(p21*K)-Ko; float3 oy21=glMod3(floor(p21*K),7.0)*K-Ko; float3 oz21=floor(p21*K2)*Kz-Kzo;
  float3 ox22=frac(p22*K)-Ko; float3 oy22=glMod3(floor(p22*K),7.0)*K-Ko; float3 oz22=floor(p22*K2)*Kz-Kzo;
  float3 ox23=frac(p23*K)-Ko; float3 oy23=glMod3(floor(p23*K),7.0)*K-Ko; float3 oz23=floor(p23*K2)*Kz-Kzo;
  float3 ox31=frac(p31*K)-Ko; float3 oy31=glMod3(floor(p31*K),7.0)*K-Ko; float3 oz31=floor(p31*K2)*Kz-Kzo;
  float3 ox32=frac(p32*K)-Ko; float3 oy32=glMod3(floor(p32*K),7.0)*K-Ko; float3 oz32=floor(p32*K2)*Kz-Kzo;
  float3 ox33=frac(p33*K)-Ko; float3 oy33=glMod3(floor(p33*K),7.0)*K-Ko; float3 oz33=floor(p33*K2)*Kz-Kzo;
  #define WDIST(a,b,c) (a*a+b*b+c*c)
  float3 d11=float3(WDIST(Pfx+jitter*ox11,Pfy.x+jitter*oy11,Pfz.x+jitter*oz11));
  float3 d12=float3(WDIST(Pfx+jitter*ox12,Pfy.x+jitter*oy12,Pfz.y+jitter*oz12));
  float3 d13=float3(WDIST(Pfx+jitter*ox13,Pfy.x+jitter*oy13,Pfz.z+jitter*oz13));
  float3 d21=float3(WDIST(Pfx+jitter*ox21,Pfy.y+jitter*oy21,Pfz.x+jitter*oz21));
  float3 d22=float3(WDIST(Pfx+jitter*ox22,Pfy.y+jitter*oy22,Pfz.y+jitter*oz22));
  float3 d23=float3(WDIST(Pfx+jitter*ox23,Pfy.y+jitter*oy23,Pfz.z+jitter*oz23));
  float3 d31=float3(WDIST(Pfx+jitter*ox31,Pfy.z+jitter*oy31,Pfz.x+jitter*oz31));
  float3 d32=float3(WDIST(Pfx+jitter*ox32,Pfy.y+jitter*oy32,Pfz.y+jitter*oz32));
  float3 d33=float3(WDIST(Pfx+jitter*ox33,Pfy.z+jitter*oy33,Pfz.z+jitter*oz33));
  #undef WDIST
  float3 d1a=min(d11,d12); d12=max(d11,d12);
  d11=min(d1a,d13); d13=max(d1a,d13); d12=min(d12,d13);
  float3 d2a=min(d21,d22); d22=max(d21,d22);
  d21=min(d2a,d23); d23=max(d2a,d23); d22=min(d22,d23);
  float3 d3a=min(d31,d32); d32=max(d31,d32);
  d31=min(d3a,d33); d33=max(d3a,d33); d32=min(d32,d33);
  float3 da=min(d11,d21); d21=max(d11,d21);
  d11=min(da,d31); d31=max(da,d31);
  d11.xy=(d11.x<d11.y)?d11.xy:d11.yx;
  d11.xz=(d11.x<d11.z)?d11.xz:d11.zx;
  d12=min(d12,d21); d12=min(d12,d22); d12=min(d12,d31); d12=min(d12,d32);
  d11.yz=min(d11.yz,d12.xy); d11.y=min(d11.y,d12.z); d11.y=min(d11.y,d11.z);
  return sqrt(d11.xy);
}

// === 红锦鲤红斑场: 自写确定性F1 worley (sin-hash细胞点, 27邻域) ===
// worley3D在此调用域返回恒0 — 本函数自包含无依赖,
// 细胞点=格中心±0.35hash偏移, 返回最近距离(细胞单位)
float koiWorleyF1(float3 P){
    float3 base = floor(P);
    float best = 1e4;
    for(int dz = -1; dz <= 1; dz++)
    for(int dy = -1; dy <= 1; dy++)
    for(int dx = -1; dx <= 1; dx++){
        float3 g = base + float3((float)dx, (float)dy, (float)dz);
        float3 h = frac(sin(float3(dot(g, float3(127.1, 311.7, 74.7)),
                                dot(g, float3(269.5, 183.3, 246.1)),
                                dot(g, float3(419.2, 371.9, 88.6)))) * 43758.5453);
        float3 cp = g + 0.5 + (h - 0.5)*0.7;
        float3 d3 = P - cp;
        best = min(best, dot(d3, d3));
    }
    return sqrt(best);
}

// === 参数化循环Worley: 用于炫彩发光蝶等动态效果 ===
// density: 细胞密度(越大越密)
// time: 时间(秒)
// period: 循环周期(秒), 0=不循环
// speed: 变化速度倍率
// 返回 vec2(F1, F2)
// 无缝循环实现: 4相位偏移+双线性混合 (cross-fade) —
//   在周期内取4个等距相位点的worley值, 按循环位置加权混合,
//   保证 t=0 与 t=period 结果完全一致 (无缝循环)
float2 worleyAnim2D(float2 uv, float density, float time, float period){
  float jit = 1.0;
  if(period > 0.01){
    float phase = frac(time / period);  // 0~1 循环位置
    // 4个相位点的偏移 (等距分布在周期内)
    static const float off[4]={0.0, 0.25, 0.5, 0.75};
    // 每个相位点的UV偏移: 沿圆形轨迹 (连续变化)
    float2 offs[4];
    for(int i=0;i<4;i++){
      float a = off[i] * 6.2831853;
      offs[i] = float2(cos(a), sin(a)) * 0.35 + float2(off[i], off[i]*0.5) * 0.25;
    }
    // 计算4个相位点的worley值
    float2 w0 = worley2D((uv + offs[0]) * density, jit);
    float2 w1 = worley2D((uv + offs[1]) * density, jit);
    float2 w2 = worley2D((uv + offs[2]) * density, jit);
    float2 w3 = worley2D((uv + offs[3]) * density, jit);
    // 双线性混合: 相邻两个相位点按距离加权
    float fp = phase * 4.0;  // 0~4
    int i0 = (int)(floor(fp)) % 4;
    int i1 = (i0 + 1) % 4;
    float t = frac(fp);
    float2 wi0 = (i0==0?w0:(i0==1?w1:(i0==2?w2:w3)));
    float2 wi1 = (i1==0?w0:(i1==1?w1:(i1==2?w2:w3)));
    // 平滑插值: 用smoothstep避免线性拐点
    float st = t * t * (3.0 - 2.0 * t);
    return lerp(wi0, wi1, st);
  }
  // 非循环: 线性偏移
  float2 offset = float2(time*0.1, time*0.08);
  return worley2D((uv + offset) * density, jit);
}

// === FBM Worley: 多频段叠加, 产生更丰富纹理 ===
// 返回FBM叠加后的F1值 (范围近似[0,1.5])
float worleyFBM(float2 uv, float density, int octaves){
  float sum = 0.0;
  float amp = 1.0, freq = 1.0, norm = 0.0;
  float jit = 1.0;
  for(int i=0;i<octaves;i++){
    float2 w = worley2D(uv * freq * density, jit);
    sum += amp * w.x;
    norm += amp;
    amp *= 0.5;
    freq *= 2.0;
  }
  return sum / norm;
}


// === 参数化连续Worley: jitter可控, 连续变化 ===
// density: 细胞密度, jitter: 特征点抖动(0=规则网格, 1=完全随机)
// returns vec2(F1, F2)
float2 worleyParam(float2 uv, float density, float jitter){
  return worley2D(uv * density, clamp(jitter, 0.0, 1.0));
}

float2 fragToImageUv(){
  if(uMaskUvLocal != 0){
    return float2(gl_FragCoord.x / max(uScreenSize.x, 1.0),
                1.0 - gl_FragCoord.y / max(uScreenSize.y, 1.0));
  }
  float sx = gl_FragCoord.x;
  float sy = uScreenSize.y - gl_FragCoord.y;
  float dx = sx - uAtmosCenter.x, dy = sy - uAtmosCenter.y;
  float lx = uAtmosCosSin.x * dx + uAtmosCosSin.y * dy;
  float ly = -uAtmosCosSin.y * dx + uAtmosCosSin.x * dy;
  return float2(lx / max(uAtmosDisp.x, 1.0) + 0.5, ly / max(uAtmosDisp.y, 1.0) + 0.5);
}

float atmosCoverage(uint pType){
  if(uAtmosMode == 0) return 1.0;  float2 iu = fragToImageUv();
  bool inImg = iu.x >= 0.0 && iu.x <= 1.0 && iu.y >= 0.0 && iu.y <= 1.0;
  float m = inImg ? uAtmosMask.Sample(s0, clamp(iu, 0.0, 1.0)).r : 0.0;
  if(uAtmosMode == 1){
    if(pType != 11u) return 1.0;
    return m;
  }
  // obstacle列表不含6u(鱼群) — 鱼的活动域只由水面线框
  // mask(cs_emit/cs_physics uWaterMask)限制, 禁止柔体/障碍mask裁切鱼!
  // 保留: 7叶/8雪雹/9蒲公英/11云雾/13烟花 = 天气型避开柔体
  if(pType!=7u && pType!=8u && pType!=9u && pType!=11u && pType!=13u) return 1.0;
  return 1.0 - m;
}

// ============================================================================
// fsLightDir: 从UI参数(roll°,pitch°,强度)重建归一化光源方向L
// ============================================================================
// 需求来源: 用户通过UI"光照方向"滑条实时调整光照角度, 验证normal map高光和各向异性效果
// 数据来源: uLightDir(vec3 uniform): x=roll°, y=pitch°, z=强度(0~2). CPU从lightDirRoll_/Pitch_/Str_传入
// 原理: L=cos(p)·[Rz(roll)·L0]+sin(p)·(−cos r,sin r,0) — pitch从正面光
//   (0°)向roll屏幕方位俯仰插值到该方位直射(90°); 与VS中vLight的计算保持一致
// 合理性: 覆盖完整球面方向, roll方位/pitch俯仰与UI滑条语义一致; 全域无零向量
// ============================================================================
float3 fsLightDir(){
    // #2566: 模型域(vType≥17)光源方向取weather太阳(可选项默认关) —
    // uSunOverride.xyz=视空间方向(世界→视=Z翻转, 模型域camPitch=0无需再旋)
    if (uSunOverride.w > 0.5 && vType >= 17u) return uSunOverride.xyz;
    // per-emitter 光照(全类型): VS按粒子归属emitter填充vEmLight —
    // 调一个粒子的光照角度/强度, 其它粒子不变
    float4 lightParams = vEmLight;
    float rr=radians(lightParams.x);            // roll角度→弧度
    float pr=radians(lightParams.y);            // pitch角度→弧度
    // pitch向roll屏幕方位d=(−cos,sin,0)俯仰插值(默认(90,90)=直射照亮背部):
    //   L = cos(p)·[Rz(roll)·L0] + sin(p)·d(roll), 归一化
    // pitch=0→Rz(roll)·L0; pitch=90°→纯屏幕方位
    // (90,90)→(0,1,0)精确天顶直射背部; (270,90)→(0,−1,0)底光; 180°→逆光;
    // 全域(roll,pitch)无零向量(数值验证)。L0=vec3(0.3,0.4,0.8)内联。
    float cr=cos(rr),sr=sin(rr);
    float3 A=float3(cr*0.3-sr*0.4, sr*0.3+cr*0.4, 0.8);
    float3 B=float3(-cr, sr, 0.0);
    float3 L = normalize(cos(pr)*A + sin(pr)*B);
    // 俯视(camPitch)把法线RotX转向视图下方, 而L固定视图空间朝上 → 鱼背
    // NdotL≈0整体背光全黑。L随vCamPitch同变换(光源世界固定, 太阳不随
    // 相机转) → 俯仰视角光照物理一致。
    // vCamPitch=VS本粒子mesh的view转角(家族A=θ; 鱼=
    // camEffAng+锚=θ), 与顶点法线用同一Rx旋转 → "灯光与顶点
    // 法线同转"的view刚体语义在此定义侧成立(光源世界固定)。
    float ca2=cos(vCamPitch), sa2=sin(vCamPitch);
    return normalize(float3(L.x, L.y*ca2 - L.z*sa2, L.y*sa2 + L.z*ca2));
}

// ============================================================================
// ============================================================================
// pbrShadeMesh: 完整的逐像素物理正确PBR着色 (Normal Map + GGX Specular + Aniso)
// ============================================================================
// 需求:
//   - normal map必须有可见的高光效果; 各向异性必须有各向异性;
//     光照参数改变必须对效果有影响; normal map绝不能污染纹理颜色
//   - 参考标准: Cook-Torrance PBR BRDF(Karis 2013 SIGGRAPH课程的公开方案)
//
// 数据来源(所有输入):
//   baseColor    — 调用方从纹理采样/程序化着色获得的原始颜色
//   uv           — 翅膀UV(wingUV=vec2(fract(utag), vUV.y))或身体UV(vec2(bodyPos,vUV.y))
//   seed         — 粒子随机种子(particleData[base+13]), 使每只昆虫鳞片纹理不同
//   normalFreq   — 每物种翅脉密度: 蝶类35-40, 蜻蜓55, 蜜蜂50 (调用方设置)
//   normalStrength— 法线扰动幅度: 调用方传入0.8-1.0
//   roughness    — PBR粗糙度: Morpho 0.30(光滑虹彩), Bee 0.50(粗糙), 调用方按物种设置
//   metallic     — 金属度: Morpho/Beetle 0.5(半金属虹彩), 其他 0.0
//   specScale    — 高光强度: 蝶类0.3-0.5, 自定义色0.15
//   vNormalVS/vTangentVS/vBitangentVS — VS输出的视图空间法线/切线/副切线(含flap+camPitch)
//   vRim — VS输出的掠射角因子(含flap+roll/pitch+camPitch旋转)
//   uAniso — CPU传入的各向异性颜色(xyz)+强度(w), 来自UI面板
//   uLightDir — CPU传入的光照方向(roll°/pitch°/强度), 来自UI面板
//   uUseNormalMap — CPU传入的法线贴图开关, 来自UI面板复选框
//
// 输出: 最终颜色 = 漫反射(diffuse) + 镜面反射(specular) + 各向异性(aniso)
//
// 核心原则(不可违反!):
//   1. 法线贴图(normal map)只影响光照计算(N→NdotL/NdotV/NdotH/Aniso)
//      绝不直接修改baseColor! baseColor是纹理/程序化着色的结果, 法线贴图只做光照修饰!
//   2. 法线扰动用Perlin噪声(C1连续)而非dFdx(离散跳变)→ 消除棋盘格纹路
//   3. 各向异性 = 掠射角效应 + 各向异性方向调制 → 模拟鳞片角度依赖散射
// ============================================================================
// ============================================================================
// pbrShadeMesh: 完整的逐像素物理正确PBR着色 (Normal Map + GGX Specular + Aniso)
// (通用渲染架构: BRDF数学主体在 glsl/common/pbr_core.glsl pbrShadeCore —
//  粒子管线与FBX场景查看器(glsl/scene/fs_scene_mesh.glsl)统一单一事实源。
//  本函数=粒子管线条目: 视图空间V=(0,0,1) + perlin贴图法线扰动 + per-emitter
//  参数装配。核心原则不变: 法线贴图只影响光照, 绝不修改baseColor!)
// ============================================================================
// pbrShadeMeshArt: pbrShadeMesh全参版 — artNSlot≥0=器物专用结构化法线图槽
// (#2662风主#12541: 高度场与albedo同布局, 板缝/箍/标签凹凸逐像素对齐;
// rawUV=mesh原始UV(vUV)映射法线槽自身矩形; -1=原Perlin噪声路径)
float3 pbrShadeMeshArt(float3 baseColor, float2 uv, float seed,
                  float normalFreq, float normalStrength,
                  float roughness, float metallic, float specScale,
                  int artNSlot, float2 rawUV){

    // === 开关: UI关闭法线贴图时, 强制normalStrength=0 ===
    // per-type: 从uTypeNormalWind[vType]读取; 昆虫(type16)用per-emitter值(多发射器不互串)
    float4 normalWind = vEmNormal;
    float useNormalMap = normalWind.x;   // 0 or 1
    float normalStrengthUI = normalWind.y;
    if(useNormalMap < 0.5) normalStrength = 0.0;
    else normalStrength = normalStrengthUI;  // 用UI滑块的值覆盖调用方传入的值

    // === 光照参数 ===
    // 全类型per-emitter(vEmLight由VS按粒子归属emitter填充) — 调一个粒子光照不再影响其它
    float4 lightParams = vEmLight;
    float3 L = fsLightDir();                             // 归一化光源方向(视图空间), 由fsLightDir()从per-emitter角度重建
    float lStr = clamp(lightParams.z, 0.0, 2.0);        // per-type 光照强度

    // === 视线/法线 (视图空间约定: 相机看-Z, mesh面向相机 → V=(0,0,1)) ===
    float3 V = float3(0.0, 0.0, 1.0);
    float3 N = normalize(vNormalVS);          // 几何法线: mesh法线经旋转, 平滑
    // 视线判定: N.z<0=几何背面(法线插值平滑零噪声) → 翻转
    if (N.z < 0.0) N = -N;
    float3 geoN = N;                           // 平滑几何法线(各向异性/漫反射用)
    float3 T = normalize(vTangentVS);          // 切线T: 翅长方向(mesh X轴经旋转)
    float3 B = normalize(vBitangentVS);        // 副切线B: 翅法线方向(mesh Y轴经旋转)

    // === 程序化法线贴图 → 微观凹凸(仅高光用) ===
    // N_spec哨兵(-100)=未扰动 → core内部直接用几何法线
    float3 N_spec = float3(-100.0, -100.0, -100.0);
    if(useNormalMap != 0 && normalStrength > 0.001){
        if(artNSlot >= 0 && artNSlot < uAtlasCount){
            // #2662 器物结构化法线: atlas同页布局采样(R=amp G/B=梯度/4编码),
            // 与albedo特征逐像素对齐 — 板缝槽/桶箍凸/标签贴面真凹凸
            // #12548凹凸方向根修: 高度场扰动一阶公式 N = geoN − T·h_u − B·h_v
            // (T=∂P/∂u, B=∂P/∂v; 正梯度叠加=凹槽渲染成凸脊, 木箱板缝凸出
            // 实测即此; 符号取负后板缝凹槽/钉坑/开裂纹=凹, 箍/标签/筋带=凸)
            float4 aaN = uAtlasUVs[artNSlot];
            float2 nuv = lerp(aaN.xy, aaN.zw, rawUV);
            float3 ns = uTextureAtlas.SampleLevel(s0,
                float3(nuv, (float)uAtlasPages[artNSlot]), 0.0).rgb;
            float dhdx = ns.g * 4.0 - 2.0;
            float dhdy = ns.b * 4.0 - 2.0;
            float amp  = ns.r;    // 局部浮雕幅度(玻璃/釉低, 木石/缝高)
            N_spec = geoN - (T * dhdx + B * dhdy)
                          * normalStrength * (0.35 + 0.85 * amp);
        } else {
            float tileScale = normalFreq / 8.0;
            float2 perlinUV = uv * tileScale + float2(seed * 0.7, seed * 0.3);
            float3 normalSample = uPerlinNormalTex.Sample(s0, perlinUV).rgb;
            float dhdx = normalSample.g * 4.0 - 2.0;  // 解码梯度dx (CPU端/4编码)
            float dhdy = normalSample.b * 4.0 - 2.0;  // 解码梯度dy
            N_spec = geoN + (T * dhdx + B * dhdy) * normalStrength * 0.8;
        }
    }

    // === 共享PBR核心 (BRDF数学单一事实源, 与FBX场景查看器完全同源) ===
    // #2566 模型域(vType≥17)IBL+阴影: 门控关闭时shadowMul=1/iblCtl=0
    // → pbrShadeCore内逐位旧观感(零回归)
    float shadowMul = 1.0;
    float4 iblCtl = float4(0.0, 0.0, 0.0, 0.0);
    if ((uModelIbl.x > 0.5 || uShadowCtl.x > 0.5) && vType >= 17u) {
        // 世界px域3D位重建: beh17/18恒persp=1 → vLocalPos.xy=worldPos.xy,
        // vLocalPos.z=viewZ → worldZ = camDist(=uShadowCtl.z) - viewZ
        float3 wpos = float3(vLocalPos.xy, uShadowCtl.z - vLocalPos.z);
        if (uShadowCtl.x > 0.5) {
            float4x4 svp = float4x4(uShadowVP0, uShadowVP1, uShadowVP2, uShadowVP3);
            float3 luvz = mul(svp, float4(wpos, 1.0)).xyz;
            shadowMul = pbrShadowFactor(luvz, saturate(dot(N, L)), uShadowCtl.y,
                                        float2(1.0 / 1024.0, 1.0 / 1024.0), s1);
        }
        // z=1: 粒子视空间(+Z朝相机)→天空世界系(+Z向前)翻Z
        if (uModelIbl.x > 0.5)
            iblCtl = float4(1.0, uModelIbl.y, 1.0, 0.0);
    }
    PbrCoreCtx C;
    C.N = N;
    C.V = V;
    C.L = L;
    C.lStr = lStr;
    C.envAmbient = uEnvAmbient;              // 全局环境光(图片平均色)
    C.ambCoef = max(lightParams.w, 0.0);     // 环境光系数(乘法总开关, >1纯白基底)
    C.aniso = vEmAniso;                      // 各向异性 xyz=颜色 w=强度
    C.useNormalMap = useNormalMap;
    C.normalStrength = normalStrengthUI;
    C.roughness = roughness;
    C.metallic = metallic;
    C.specScale = specScale;
    C.shadowMul = shadowMul;
    C.iblCtl = iblCtl;
    return pbrShadeCore(baseColor, N_spec, C, s0);
}
// #2662: 8参旧签名=转发(昆虫/鱼同源调用零变化); 器物结构化法线走Art版
float3 pbrShadeMesh(float3 baseColor, float2 uv, float seed,
                  float normalFreq, float normalStrength,
                  float roughness, float metallic, float specScale){
    return pbrShadeMeshArt(baseColor, uv, seed, normalFreq, normalStrength,
                           roughness, metallic, specScale, -1, float2(0.0, 0.0));
}
float3 blackbodyApprox(float t){
 t=clamp(t,0.0,1.0);
 float3 c=lerp(float3(0.05,0.0,0.0),float3(0.85,0.08,0.0),smoothstep(0.0,0.28,t));
 c=lerp(c,float3(1.0,0.35,0.02),smoothstep(0.18,0.48,t));
 c=lerp(c,float3(1.0,0.82,0.25),smoothstep(0.40,0.72,t));
 return lerp(c,float3(1.0,0.97,0.88),smoothstep(0.65,1.0,t));
}

// 盒壁软衰减 — 密度必须在包围盒边缘归零, 消灭面片剪影
// 云雾生消: 寿命比例前25%淡入、后25%淡出 (线性; 禁止二次Hermite把有效过渡压成一瞬)
// age=已过寿命比例(0→1), lifeR=剩余寿命比例(1→0)
float volCloudLifeFade(float age, float lifeR){
 float tin=clamp(age/0.25, 0.0, 1.0);
 float tout=clamp(lifeR/0.25, 0.0, 1.0);
 return tin*tout;
}
float volSoftBound(float3 p){
 float b=max(abs(p.x),max(abs(p.y),abs(p.z)));
 return 1.0 - smoothstep(0.28, 0.92, b);
}
// 云雾: 盒只防 raymarch 漏边; 外形严禁吃盒 (否则方块洋葱)
// 注意: 必须 edge0<edge1; 降序 smoothstep 在部分驱动上恒为0 → 整团消失
float volSoftBoundCloud(float3 p){
 float b=max(abs(p.x),max(abs(p.y),abs(p.z)));
 return 1.0 - smoothstep(0.96, 1.05, b);
}
float volSoftEllipsoid(float3 p, float3 scale){
 float r=length(p*scale);
 return 1.0 - smoothstep(0.12, 0.82, r);
}
// 球形包络: fallK 越大越收成小团、边越硬
// volCloudCore内已用warped r直接计算exp(-r²fallK), 此函数无调用者
// float volSoftEllipsoidCloud(float3 p, float3 scale, float fallK){
//  float r2=dot(p*scale, p*scale);
//  return exp(-r2*fallK);
// }
float volFbm3(float3 p){
 float n=perlin3D(p)*0.5+0.5;
 n=0.50*n + 0.28*(perlin3D(p*2.07+3.1)*0.5+0.5)
         + 0.14*(perlin3D(p*4.2+7.7)*0.5+0.5)
         + 0.08*(perlin3D(p*8.1+13.0)*0.5+0.5);
 return n;
}
float3 volNoiseP(float3 p, float seed, float3 adv, float tSlow){
 float s=frac(seed*0.00137);
 return p*1.4 + float3(s*17.1, s*31.7, s*9.3) + adv + float3(0.0, tSlow, 0.0);
}
float volFbm2(float3 p){
 float n=perlin3D(p)*0.5+0.5;
 return 0.55*n + 0.30*(perlin3D(p*2.03+3.1)*0.5+0.5) + 0.15*(perlin3D(p*4.1+7.7)*0.5+0.5);
}
// 云雾核心: 球形收光必须在 |p|<~0.75 内结束 — 禁止吃到单位盒竖直面
// rKill 只用升序 smoothstep; 盒衰减只防漏边不参与外形
float volCloudCore(float3 p, float3 scl, float densAmt, float soft, float eRate, float seed,
                   float edgeWiden, float wispy, int style, out float nOut){
 // 性能 early-out: raymarch 进入盒面时 boxR≈1.0, 前几步 dens 必然为 0
 // boxKill 在 boxR>0.88 时 = 0; rKill 在 r>rHi 时 = 0
 // 这些区域跳过全部 perlin3D (6次/fragment×无效步数), 只做 1 次距离判断
 float boxR0=length(p);
 if(boxR0 > 0.88){ nOut=0.0; return 0.0; }
 float softN=clamp(soft/1.5, 0.0, 1.0);
 float softEff=clamp(softN+(edgeWiden-1.0)*0.08, 0.0, 1.0);
 // 用近球形度量, 避免 scl 把某一轴拉到盒壁
 float r=length(p*scl);
  // style5烟雾scl等轴 → r纯径向 → raymarch定步长采样陡峭径向exp(-r²fallK)
  // 时产生同心环带混叠(洋葱层次感); 云雾靠扁scl各向异性+更低fallK掩盖。
  // 位置低频perlin扰动半径 r'=r*(1+0.38*wn(p)) — 沿任何射线wn都在变化,
  // r'非单调 → 径向环带彻底破碎; wn频率≈整粒尺度(凹坑不是麻点), seed隔离粒子
  // (方向基warp不可用: 过中心射线dir恒定→中心区仍纯径向)
   if(style==5){
    // 中频warp破碎径向环带(单八度频率3.2, 幅度0.34) —
    // 不采高频wn2(每次volCloudCore调用省1次perlin3D;
    // raymarch 10步×10团重叠时显著)。
    float wn  = perlin3D(p*scl*3.2 + float3(seed*0.013, seed*0.007, seed*0.017));
    r *= 1.0 + wn*0.34;
    if(r > 0.84){ nOut=0.0; return 0.0; }
   } else if(r > 0.78){ nOut=0.0; return 0.0; }  // rKill 二级 early-out (非style5路径不变)
  // 最软也要 fallK≥3.2 / rHi≤0.78, 否则填满盒子 → 左右竖切边
  float fallK=lerp(9.0, 3.4, softEff);
  if(style==1) fallK=lerp(8.2, 3.8, softEff);
  if(style==0) fallK=lerp(8.5, 3.6, softEff);
   if(style==4) fallK=lerp(10.5, 6.0, softEff);   // 棉花白云: 适度 fallK → 边缘清晰但体积充实
   if(style==5) fallK=lerp(9.5, 5.5, softEff);   // 烟雾: 降fallK壳层更厚更柔, 配合warp压制残余环带
  float rLo=lerp(0.26, 0.42, softEff);
  float rHi=lerp(0.58, 0.76, softEff);
  if(style==1){ rLo=lerp(0.22, 0.38, softEff); rHi=lerp(0.52, 0.72, softEff); }
   if(style==4){ rLo=lerp(0.30, 0.38, softEff); rHi=lerp(0.60, 0.74, softEff); } // 棉花: 宽体积+锐过渡(比style1略窄)
    if(style==5){ rLo=lerp(0.26, 0.36, softEff); rHi=lerp(0.58, 0.74, softEff); } // warp把边缘样本外推→放宽rHi补偿, 保持覆盖稳定不引入稀疏闪烁
  float rKill=1.0-smoothstep(rLo, rHi, r);
  rKill=pow(rKill, (style==4)?1.15:1.0);  // 棉花: 轻微锐化外缘
 float boxKill=1.0-smoothstep(0.72, 0.88, boxR0);
 // 直接用(warped)r计算=exp(-r²fallK) —
 // style5的r已含噪声warp → env等值面非球面, 同心壳破碎
 float env=exp(-r*r*fallK)*rKill*boxKill;
 float t=(eRate<=1e-5)?0.0:(uTime*eRate);
 // 风致平流(per-emitter) — 密度场噪声坐标沿风向滚动。
 // vWindDrv/vWindDir 由VS按粒子归属emitter计算(风力×风感度/12 与外部风取大),
 // 多发射器(云雾+烟雾共存)各自独立, 修改任一参数不再互串。
 // 速度 = drive×2.0单位/s (满风drive=1 → 2单位/s×盒半宽~500px = 1000px/s
 // ≈ 与物理平流×30同量级; 参考"变化"eRate默认0.24→0.096单位/s, 满风为其~20倍)。
 float3 advOff = float3(vWindDir.x, vWindDir.y, 0.0) * (vWindDrv * 2.0) * uTime;
 float freq=(style==0)?2.00:((style==1)?1.50:((style==2)?1.55:((style==4)?1.25:1.35)));
 float3 q=p*scl*freq + float3(seed*0.011, seed*0.006, seed*0.015) + advOff;
 float3 q2=p*scl*(freq*2.10) + float3(seed*0.019, 0.0, seed*0.010) + advOff*1.4;
 float3 q3=p*scl*(freq*3.40) + float3(seed*0.027, seed*0.013, 0.0) + advOff*1.9;
  if(t>0.0){
   float rise=(style==0)?1.20:((style==1)?0.50:0.85);
   float tScale=(style==4)?1.6:1.0;  // 棉花白云: 更大时间偏移系数
   q+=float3(t*0.40*tScale, -t*rise*tScale, t*0.30*tScale);
   q2+=float3(-t*0.28*tScale, -t*rise*0.65*tScale, t*0.50*tScale);
   q3+=float3(t*0.20*tScale, -t*rise*0.40*tScale, -t*0.28*tScale);
   // 涡流warp用2次perlin — z轴复用x轴噪声
   // (wx*0.35正交摆动), 视觉等效(翻滚随机性保留), 每步省1次perlin3D。
   float tw=t*((style==0)?0.50:0.26);
   if(style==4) tw=t*0.55;  // 棉花: 增强空间域调制
   float wx=perlin3D(q*0.40+float3(tw,0.0,0.0));
   float3 w=float3(wx, perlin3D(q*0.40+float3(wx*0.5, tw+19.0, 0.0)), wx*0.35);
   w.y += 0.35*wx;
   float wAmp=(style==4)?0.90:0.55;  // 棉花: 更大涡流偏移幅度
   q+=w*(0.20+wAmp*clamp(eRate,0.0,1.5));
  }
 float n=perlin3D(q)*0.5+0.5;
 float n2=perlin3D(q2)*0.5+0.5;
 float n3=perlin3D(q3)*0.5+0.5;
 nOut=clamp(n*0.50+n2*0.35+n3*0.15, 0.0, 1.0);
 // 絮状镂空 — 谷底接近 0, 禁止填成实心椭圆
 float body=lerp(0.02, 1.20, n)*lerp(0.05, 1.0, n2)*lerp(0.30, 1.0, n3);
 if(style==0){
  // 水蒸气: 细丝可见 (勿动 style1 白云)
  float strand=smoothstep(0.22, 0.68, n)*smoothstep(0.20, 0.64, n2);
  body=lerp(body*0.22, body, strand);
  body*=lerp(0.70, 1.0, 1.0-wispy*0.35);
 } else if(style==1){
  // 水汽云: 柔和半透明水汽感 (低对比 fluff, 边缘柔, 与棉花白云 style4 形成对比)
  float fluff=n*0.45+n2*0.38+n3*0.17;
  body=lerp(0.02, 1.20, smoothstep(0.30, 0.70, fluff))*lerp(0.30, 1.0, n2);
  } else if(style==4){
   // 棉花白云: 大团块聚合 — 用大尺度perlin做"雕刻"而非"镂空"
   // 关键: body大部分区域保持可见, 但在perlin低值区域显著压暗→创造密度谷
   float3 cp1 = q*0.40 + float3(0.0, 0.0, 0.0);
   float3 cp2 = q*0.50 + float3(5.1, -3.3, 1.4);
   // 大尺度perlin: 决定哪里有团块(高值)哪里有谷(低值)
   float g1 = perlin3D(cp1)*0.5+0.5;
   float g2 = perlin3D(cp2)*0.5+0.5;
   // carving: 低值区压暗但不归零 → 保持可见但有密度变化
   float carve1 = smoothstep(0.15, 0.65, g1);  // g1<0.15→carve=0(暗谷), g1>0.65→carve=1
   float carve2 = smoothstep(0.20, 0.70, g2);
   // OR逻辑: 只要一个perlin高就保留 → 保持大面积可见
   float cloudCarve = max(carve1, carve2*0.8);
   // 额外乘法: 两层都中等时加亮 (创造峰)
   float lumpBoost = carve1 * carve2;
   // 基础fluff
   float fluff = n*0.35 + n2*0.35 + n3*0.30;
   float baseFluff = lerp(0.15, 0.90, smoothstep(0.25, 0.75, fluff));
   body = baseFluff * cloudCarve + lumpBoost * 0.30;
   body = clamp(body, 0.0, 1.35);
   } else if(style==2){
    // 雾气: 薄纱仍可见
    body=lerp(0.14, 1.00, n)*lerp(0.28, 1.0, n2)*lerp(0.50, 1.0, n3);
    } else if(style==5){
     // 烟雾: 大尺度噪声雕块(参照棉花白云style4) — 团块聚合无洋葱壳
     // 与style4区别: 无lumpBoost尖峰, 雕谷更深(smoothstep 0.12起), 保持烟的连续丝缕
     // 单雕块采样 — carve的max(carve1, carve2*0.85)与
     // 单雕块+更深谷阈值视觉等效(团块聚合形态由g1主导), 每步省1次perlin3D。
     float3 cp1 = q*0.45 + float3(0.0, 0.0, 0.0);
     float g1 = perlin3D(cp1)*0.5+0.5;
     float carve1 = smoothstep(0.10, 0.62, g1);
     float cloudCarve = carve1;
     float fluff = n*0.40 + n2*0.35 + n3*0.25;
     float baseFluff = lerp(0.20, 1.00, smoothstep(0.22, 0.72, fluff));
     body = baseFluff * cloudCarve;
     body = clamp(body, 0.0, 1.30);
    } else {
   // 毒气等
   float carve=smoothstep(0.20, 0.68, n2);
   body=lerp(0.16, 1.20, n)*lerp(0.30, 1.0, carve)*lerp(0.50, 1.0, n3);
  }
  body*=lerp(1.0, lerp(0.45, 1.0, n2), clamp(wispy,0.0,1.0)*0.55);
  body=clamp(body, 0.0, 1.30);
  // 移除 max(densAmt, 0.25) 下限 — 否则体积参数(densMul)无法将密度降到0
  // 其他style的densMul均>1.0, 移除下限不影响它们
  return env*body*densAmt;
 }
// 火焰黑体: 深红→橙→黄, 严禁冲白
float3 fireBody(float t){
 t=clamp(t,0.0,1.0);
 float3 c=lerp(float3(0.12,0.01,0.0), float3(0.95,0.18,0.02), smoothstep(0.0,0.35,t));
 c=lerp(c, float3(1.0,0.45,0.04), smoothstep(0.28,0.62,t));
 return lerp(c, float3(1.0,0.78,0.18), smoothstep(0.55,0.92,t));
}
// 非随机模型: 自定义色主导 (参考树叶); 随机模型保留程序化色
float3 applyUserColor(float3 baseCol){
 if(vAtlasColor != 0) return baseCol;
 if(vType==11u || vType==12u) return max(vColor.rgb, float3(0.02,0.02,0.02));
 if(vType==10u){
  float3 t=max(vColor.rgb, float3(0.02,0.02,0.02));
  float tm=max(max(t.r,t.g),t.b);
  return lerp(baseCol, baseCol*(0.55+0.45*t/max(tm,1e-3)), 0.22);
 }
 float lum = max(dot(baseCol, float3(0.299, 0.587, 0.114)), 0.12);
 return lerp(baseCol, max(vColor.rgb, float3(0.0,0.0,0.0)) * (0.40 + 0.90 * lum), 0.90);
}

// 体积密度 — 纯程序化, 无贴图; 外观完全由物理状态 + 柏林噪声驱动
float volDensity(float3 p, uint type, float splash, out float3 emitCol, out float absorb){
 emitCol=float3(0.0,0.0,0.0); absorb=1.0;
 float dens=0.0;
 float age=clamp(vAge,0.0,1.0);
 float lifeT=clamp(1.0-vLifeRatio,0.0,1.0);
 // 寿命生消: 新生即可见(≥0.4), 中段满开, 临终淡出 — 禁止 lifeT=0 整团灭灯
 // 寿命门: 末端消隐; 烟/火用 age 做 FS 生消 (出生即可见)
 float death=smoothstep(0.0,0.22,vLifeRatio);
 float lifeGate=death;
 if(type==11u||type==12u){
  // 生消改乘最终 alpha (见 volumetricRaymarchAll); dens 不乘, 避免 raymarch 早饱和只剩~1s观感
  lifeGate=1.0;
 } else if(type==10u){
  // 火焰 billboard 主路径自管 25%/25%; mesh 备用也用同规则
  float tin=clamp(age/0.25,0.0,1.0);
  float tout=clamp(vLifeRatio/0.25,0.0,1.0);
  lifeGate=tin*tout;
 }
 float3 adv=-vVel*(0.0015+0.001*age);
 float tSlow=uTime*0.15;

  // 类型体积分支 (#10646 拆分至 type/ 模块, 按激活集过滤编译):
  // 各模块=独立if+return(分支互斥, 语义与原else-if链等价)
  // else-if 链锚点: 类型分发回归HEAD互斥形态(独立if+return形态触发
  // fxc X8000验证器病态; 全模块被激活集过滤时链仍合法)
  if(false){}
  #include "type/fs_rain.hlsl"      // 雨丝 (type7 splash<0.5)
  #include "type/fs_splash.hlsl"    // 水花 (type14 / type7雨溅 splash<1.5)
  #include "type/fs_water.hlsl"     // 水波 (type15 / type7雨波 splash>=1.5)
  // (#2919)闪电(type9)独立类别删除 → type/fs_lightning.hlsl 片段移除
  #include "type/fs_fire.hlsl"      // 火焰 (type10)
  #include "type/fs_smoke.hlsl"     // 烟雾 (type12; #2641云雾并入: sv0-4云组+sv5-9烟组)
  #include "type/fs_snowvol.hlsl"   // 雪花体积 (type6域; 鱼body分支在mainBody处展开)
  // 默认体积: 未匹配类型的通用软椭球 (else分支 — 模块命中即跳过)
  else {
   float softE=volSoftEllipsoid(p,float3(1.2,1.2,1.2))*volSoftBound(p);
   float n=volFbm2(volNoiseP(p*3.0,vSeed,float3(0.0,0.0,0.0),0.0));
   dens=softE*(0.5+0.5*n)*lifeGate;
   emitCol=applyUserColor(float3(0.9,0.92,0.95))*1.5;
   absorb=dens*0.45;
  }

 return dens;
}

// 仅取密度 (供法线有限差分)
float densOnly(float3 p, uint type, float splash){
 float3 e; float a;
 return volDensity(p, type, splash, e, a);
}

// 密度等值面法线 — 正确折射法线, 禁止用位置向量冒充
float3 densNormal(float3 p, uint type, float splash){
 float e=0.035;
 float gx=densOnly(p+float3(e,0,0),type,splash)-densOnly(p-float3(e,0,0),type,splash);
 float gy=densOnly(p+float3(0,e,0),type,splash)-densOnly(p-float3(0,e,0),type,splash);
 float gz=densOnly(p+float3(0,0,e),type,splash)-densOnly(p-float3(0,0,e),type,splash);
 float3 g=float3(gx,gy,gz);
 float gl=length(g);
 if(gl<1e-6) return float3(0.0,0.0,1.0);
 return g/gl;
}

bool rayBox(float3 ro, float3 rd, out float t0, out float t1){
 float3 ird=1.0/rd;
 float3 t0s=(-1.1-ro)*ird; float3 t1s=(1.1-ro)*ird;
 float3 tminv=min(t0s,t1s); float3 tmaxv=max(t0s,t1s);
 t0=max(max(tminv.x,tminv.y),tminv.z);
 t1=min(min(tmaxv.x,tmaxv.y),tmaxv.z);
 return t1>max(t0,0.0);
}

// === 洋葱圈/颗粒感结论: 固定采样(j=0.5), 云内部零扰动 ===
// bodyFade门控量=OD=-ln(transm)(积分, 平滑); 离散采样max的peakDens欠采样
// 陡峭密度峰会产生~10%径向alpha阶梯, 任何per-pixel随机jitter都会把该
// 阶梯变成同量级噪点(云内部露黑底) — 无TAA的壁纸引擎不能靠per-pixel
// 随机化(时间平均不存在, 噪声必然可见)。

void volumetricRaymarchAll(inout float3 rgb, inout float alpha){
 float3 lp=vLocalPos;
 float maxC=max(abs(lp.x),max(abs(lp.y),abs(lp.z)));
 if(maxC<1e-4){alpha=0.0;return;}
 float3 pn=lp/(maxC+1e-4);
 // 从当前盒面射入内部 — 禁止写死 rd.z=-1 (翻到背面会射穿盒子导致消失)
 // 配合 main 里 FrontFacing 只画近侧壳体 → 双面可见且非双层叠绘
 float3 faceN;
 if(abs(pn.x)>=abs(pn.y) && abs(pn.x)>=abs(pn.z)) faceN=float3(sign(pn.x),0.0,0.0);
 else if(abs(pn.y)>=abs(pn.z)) faceN=float3(0.0,sign(pn.y),0.0);
 else faceN=float3(0.0,0.0,sign(pn.z));
 if(dot(faceN,faceN)<1e-6) faceN=float3(0.0,0.0,1.0);
 float3 rd=normalize(-faceN + float3(pn.xy*0.05, 0.0));
 float3 ro=pn - rd*2.2;
 float tEnter,tExit;
 if(!rayBox(ro, rd, tEnter, tExit)){alpha=0.0;return;}
 tEnter=max(tEnter,0.0);
 float path=max(tExit-tEnter,0.04);
 // 性能 early-out (云雾 type 11/12): 射线与有效云絮球(半径0.92)是否相交
 // 有效云絮在 boxR<0.88 内 (boxKill); 半径0.92保守包含全部有效区
 // 若射线最近点到原点距离>0.92, 整条射线 dens 必为0 → 跳过全部 STEPS×perlin3D
 if(vType==11u||vType==12u){
  // 射线点 p(t)=ro+rd*t; |p|^2 最小处 t*=-dot(ro,rd) (rd 单位向量)
  float tStar=-dot(ro,rd);
  float dMin=1e9;
  if(tStar<=tEnter) dMin=length(ro+rd*tEnter);
  else if(tStar>=tExit) dMin=length(ro+rd*tExit);
  else dMin=length(ro+rd*tStar);
  if(dMin>0.92){alpha=0.0;return;}
 }
  int STEPS=9;
  if(vType==7u && vSplash<0.5) STEPS=7;
  else if(vType==10u) STEPS=16;
   else if(vType==11u) STEPS=12;  // 旧云雾槽(不可达, #2641并入12; 防御保留)
   else if(vType==12u) STEPS=(vTexIdx<127.0)?12:10; // 云组=旧云雾12步; 烟组=等轴盒+0.92球early-out后10步保守
  else if(vType==15u || (vType==7u && vSplash>=1.5)) STEPS=18;
  else if(vType==14u || (vType==7u && vSplash>=0.5 && vSplash<1.5)) STEPS=14;
  float stepLen=path/(float)STEPS;
  float3 accum=float3(0.0,0.0,0.0); float transm=1.0;
  float peakDens=0.0; float softAccum=0.0;
  float3 Ldir=normalize(float3(0.3,0.85,0.35));
  float emitGain=2.4;
  if(vType==11u||vType==12u){
   // (#2641)云雾并入烟雾 — 合并后增益表(取各代表变体旧值):
   // sv0白云=旧棉花白云2.475×1.8; sv1乌云=旧乌云(水蒸气档1.45×3.0);
   // sv2蒸气=旧水蒸气01(1.45×3.0); sv3雾气=旧雾气01(1.35×2.0);
   // sv4毒气=旧毒气01(2.20); sv5热汽=旧沸腾水汽(2.9);
   // sv6酸雾=旧火山酸雾(2.0); sv7炊烟=旧炊烟袅袅(1.9);
   // sv8黑烟=旧浓密黑烟(2.0); sv9燃香=旧蜡烛余烟(1.9)
   // (type11入口已归一化12, 此处11分支仅防御)
   int svG=clamp(int(vTexIdx-(vType==11u?112.0:122.0)), 0, 9);
   if(vType==11u){ svG=clamp(svG,0,4); } // 旧云雾槽防御: 按云组处理
   if(svG==0) emitGain=2.475*1.8;      // 白云: 更亮更凝实
   else if(svG==1||svG==2) emitGain=1.45*3.0; // 乌云/蒸气
   else if(svG==3) emitGain=1.35*2.0;  // 雾气
   else if(svG==4) emitGain=2.20;      // 毒气
   else if(svG==5) emitGain=2.9;       // 热汽: 明亮通透
   else if(svG==6||svG==8) emitGain=2.0; // 酸雾/黑烟: 浓重偏暗/低albedo高absorb
   else emitGain=1.9;                  // 炊烟/燃香: 中等通透
  }
 if(vType==10u) emitGain=2.2;
 if(vType==6u) emitGain=3.6+1.4*clamp(uTypeVfx[6].y,0.0,1.5); // 闪光→更亮
 if(vType==7u && vSplash<0.5) emitGain=3.4;
 if(vType==14u || (vType==7u && vSplash>=0.5 && vSplash<1.5)) emitGain=2.1;
 if(vType==15u || (vType==7u && vSplash>=1.5)) emitGain=1.45;
 for(int i=0;i<24;i++){
  if(i>=STEPS)break;
  if(transm<0.02)break;
    // 云雾/烟雾固定采样 (j=0.5) — bodyFade的
    // peakDens=10~12步离散采样max, 欠采样陡峭密度峰(有效宽~0.38 vs 步长~0.22)
    // → 径向 ~10% alpha 阶梯(=25/255级), 与8bit量化无关。任何per-pixel随机jitter
    // 都会把该阶梯变成同量级噪点(云内部露黑底=黑色颗粒感)。
    // 治本=下方 OD 门控 (积分是平滑算子, 无阶梯), 采样本身无需抖动。
    // 其它类型保留原白噪声抗环抖动 (雨/闪电等高频细长形状无环带)
   float j;
   if(vType==11u||vType==12u){
    j=0.5;
   } else {
    j=frac(sin(dot(gl_FragCoord.xy,float2(12.9898,78.233))+(float)i*47.13+vSeed*0.017)*43758.5453);
   }
  float t=tEnter+((float)i+j)*stepLen;
  float3 pos=ro+rd*t;
  if(max(abs(pos.x),max(abs(pos.y),abs(pos.z)))>1.1) continue;
  float sb=(vType==11u||vType==12u)?volSoftBoundCloud(pos):volSoftBound(pos);
  bool slim=(vType==7u&&vSplash<0.5)||vType==6u;   // (#2919)vType9闪电槽退役删除
  if(!slim && sb<0.001) continue;
  float3 emitCol; float absorb;
  float dens=volDensity(pos, vType, vSplash, emitCol, absorb);
  if(dens<0.0006) continue;
  peakDens=max(peakDens, dens);
  softAccum=max(softAccum, slim?1.0:sb);
  float shadow=1.0;
  if(vType==10u){
   shadow=lerp(0.50,1.0,clamp(0.35+pos.y*0.55,0.0,1.0));
  }
  float edgeW=slim?1.0:((vType==11u||vType==12u)?1.0:smoothstep(0.0,0.5,sb));
  float eg=emitGain;
  if(vType==10u) eg=2.6;
  accum+=transm*emitCol*dens*stepLen*eg*shadow*edgeW;
  float absMul=(vType==11u||vType==12u)?1.0:1.7;
  transm*=exp(-absorb*stepLen*absMul*edgeW);
 }
  float lifeFade=smoothstep(0.0,0.05,vLifeRatio)*smoothstep(0.0,0.12,1.0-vLifeRatio*0.04);
  // 云雾/烟雾: dens 不乘寿命门; 在最终 alpha 上按寿命 25%/25% 线性淡入淡出
   // 寿命≥29.9s顶格写 initLife=1e5(无限寿命) → age比例≈0 →
   // volCloudLifeFade 恒0 = 云雾/烟雾整团消失。
   // 无限寿命用绝对秒淡入(3s, 出生另有 endFade 0.66s 双保险), 常显由 oob 回收管
  if(vType==11u||vType==12u){
   if(vInitLife > 1000.0){
    lifeFade = smoothstep(0.0, 3.0, clamp(vAge,0.0,1.0)*vInitLife);
   } else {
    lifeFade = volCloudLifeFade(clamp(vAge,0.0,1.0), clamp(vLifeRatio,0.0,1.0));
   }
  }
   // === OD 门控: bodyFade 门控量=光学深度 OD=-ln(transm)(离散积分, 一阶平滑
   // 算子)而非peakDens(离散采样max, 阶梯混叠=洋葱圈) —
   // exp高斯剖面沿z的离散求和误差为指数小量 → OD(径向)完全平滑, 零环带零噪点。
   // od = 累积吸收厚度 (transm 下限 0.02 → od ≤ ~3.9); 阈值经CPU值域验证:
   // 中心od 0.07~0.16 >> 上限(中心实心), 窗落在边缘平滑衰减带(羽化连续无阶梯)
  float od = -log(max(transm, 1e-6));
   // d0/d1: 供 type9/10/其它类型分支引用, 必须在此定义
  float d0=(vType==7u&&vSplash<0.5)?0.0008:((vType==11u||vType==12u)?0.0010:0.0025);
  float d1=(vType==7u&&vSplash<0.5)?0.018:((vType==11u||vType==12u)?0.018:0.03);
  float bodyFade=(vType==11u||vType==12u||vType==10u)   // (#2919)vType9闪电槽退役删除
   ? ((vType==11u||vType==12u) ? smoothstep(0.0005,0.007,od) : smoothstep(d0,d1,peakDens))
   : smoothstep(d0,d1,peakDens)*smoothstep(0.01,0.25,softAccum);
   // 云组变体(旧云雾)上限1.65 — 亮云防冲白; 烟组1.8 (#2641合并)
   float rgbCap=(vType==11u||(vType==12u&&vTexIdx<127.0))?1.65:1.8;
  rgb=min(accum*lifeFade, float3(rgbCap,rgbCap,rgbCap));
  // 火焰额外色帽: 禁止通道顶到白
  if(vType==10u){
  // 保留黑体色阶, 只防冲白; 禁止强行压成统一橙
  float mx=max(rgb.r,max(rgb.g,rgb.b));
  if(mx>1.35) rgb*=1.35/mx;
  rgb=min(rgb, float3(1.25,1.05,0.75));
 }
  alpha=clamp((1.0-transm)*vColor.a*lifeFade*bodyFade,0.0,1.0);
 // 水花/水波: 屏幕折射 — 适度像素位移 (过大则光影来源错乱)
 bool isWater=(vType==14u||vType==15u||(vType==7u&&vSplash>=0.5));
 if(isWater){
  float cover=clamp(max(alpha, peakDens*8.0), 0.0, 1.0);
  float2 lp2w=vLocalPos.xy;
  float rad=length(lp2w);
  float2 dir=rad>1e-4 ? lp2w/rad : float2(1.0, 0.0);
  // 高度场跟形状走: 水花用冠环/飞沫, 水波用环脊 (勿用水滴穹顶)
  float h=cover*(1.0-clamp(rad*rad,0.0,1.0));
  if(vType==14u || (vType==7u && vSplash>=0.5 && vSplash<1.5)){
   float crownR=0.18+0.35*vAge;
    float dCr=(rad-crownR)*10.0;   // #3113 pow(x,2)→x*x (rad-crownR可负, 消pow负底数NaN隐患)
    h=cover*(exp(-dCr*dCr)*0.85 + exp(-rad*rad*3.0)*0.25);
  } else if(vType==15u || (vType==7u && vSplash>=1.5))
   h=cover*(0.5+0.5*sin(rad*12.0 - vAge*5.0))*smoothstep(0.02,0.15,rad);
  float2 dh=float2(ddx(h), ddy(h));
  float gLen=length(dh);
  // 法线: N=normalize(-∇h, 1); 位移只取 XY, 强度克制
  float3 N=normalize(float3(-dh*uScreenSize*0.35, 1.0));
  float pxBend=lerp(3.5, 10.0, clamp(cover,0.0,1.0)); // 强度克制
  float2 offsetPx=N.xy*pxBend;
  // 极弱形状辅助, 禁止 lp*大常数把远处像素扯过来
  offsetPx+=lp2w*pxBend*0.12;
  if(vType==15u || (vType==7u && vSplash>=1.5))
   offsetPx+=dir*(pxBend*0.25*sin(rad*12.0 - vAge*5.0))*cover;
  // 场景采样: ImageArea 用图片 UV (原图已在 GPU/像素缓存), 禁止依赖全屏回读
  float2 baseUV, sampleUV;
  if(uSceneUVMode==1){
   float2 local=float2(gl_FragCoord.x-uImgRect.x, gl_FragCoord.y-uImgRect.y);
   float2 imgSz=max(uImgRect.zw, float2(1.0,1.0));
   baseUV=float2(local.x/imgSz.x, 1.0-local.y/imgSz.y);
   float2 dlt=offsetPx/imgSz; dlt.y=-dlt.y;
   sampleUV=clamp(baseUV+dlt, 0.0, 1.0);
   baseUV=clamp(baseUV, 0.0, 1.0);
  } else {
   baseUV=float2(gl_FragCoord.x/max(uScreenSize.x,1.0), 1.0-gl_FragCoord.y/max(uScreenSize.y,1.0));
   sampleUV=clamp(baseUV+offsetPx/max(uScreenSize,float2(1.0,1.0)), 0.0, 1.0);
  }
  float3 c0=float3(0.0,0.0,0.0), c1=float3(0.0,0.0,0.0);
  if(uHasScene!=0){
   c0=uSceneTex.Sample(s0, baseUV).rgb;
   c1=uSceneTex.Sample(s0, sampleUV).rgb;
  }
  float sceneLum=dot(c1,float3(0.299,0.587,0.114));
  if(uHasScene==0 || sceneLum<0.02){
   float2 q=sampleUV*3.0;
   float w=0.5+0.5*sin(q.x*72.0+q.y*10.0)*sin(q.y*56.0);
   c1=float3(0.22,0.28,0.32)*(0.55+0.90*w);
   c0=float3(0.18,0.20,0.22);
  }
  // 轻量明暗差, 勿把位移亮度差放大成假光源
  float delta=clamp(abs(dot(c1-c0,float3(0.299,0.587,0.114)))*1.2, 0.0, 1.0);
  float3 refr=lerp(c1, c1*(0.92+0.12*delta), 0.65);
  refr*=exp(-0.08*cover);
  float aniso=pow(clamp(1.0-abs(N.z),0.0,1.0), 2.4);
  float crest=pow(smoothstep(0.02, 0.12, gLen), 6.0)*aniso;
  if(vType==15u || (vType==7u && vSplash>=1.5))
   crest=max(crest, pow(abs(sin(rad*12.0 - vAge*5.0)), 10.0)*0.35*cover);
  float bodyA=clamp(cover*0.85, 0.0, 0.88);
  float crestA=clamp(crest*0.40, 0.0, 0.32);
  // 水花缩小后 dFdx 爆炸 → 白脊盖死折射; 只压 crest, 不改 dens/尺寸
  if(vType==14u || (vType==7u && vSplash>=0.5 && vSplash<1.5)){
   float pixSpan=max(fwidth(rad), 1e-5);
   float sizeSafe=clamp(0.025/pixSpan, 0.0, 1.0);
   crest*=sizeSafe;
   crestA=clamp(crest*0.22, 0.0, 0.10);
   crestA=min(crestA, bodyA*0.18);
   bodyA=clamp(cover*0.72, 0.0, 0.78);
  }
  // 水波缩小后 dFdx 爆炸 → 白脊盖死折射; 只压 crest, dens 形状不动
  if(vType==15u || (vType==7u && vSplash>=1.5)){
   float pixSpan=max(fwidth(rad), 1e-5);
   float sizeSafe=clamp(0.025/pixSpan, 0.0, 1.0); // 屏上越大越接近1
   crest*=sizeSafe;
   // 梯度仍可能爆: 钳制 N 用的 gLen 已发生, 再硬帽 crestA
   crestA=clamp(crest*0.22, 0.0, 0.10);
   crestA=min(crestA, bodyA*0.18); // 白高光不得超过折射体
   bodyA=clamp(cover*0.72, 0.0, 0.78); // 略透, 显折射
  }
  float3 premul=refr*bodyA + float3(0.95,0.97,1.0)*crestA;
  float outA=clamp(bodyA+crestA, 0.0, 0.92);
  rgb=premul/max(outA,1e-4);
  alpha=outA;
 }
  if(vType==11u||vType==12u){
   // (#2641)云雾并入烟雾 — 云组变体(vTexIdx<127: sv0白云/1乌云/2蒸气/3雾气/4毒气)
   // 走旧云雾后处理; type11不可达仅防御(旧变体号压入云组)
   if(vType==11u||vTexIdx<127.0){
    int sv=clamp(int(vTexIdx-(vType==11u?112.0:122.0)), 0, 4);
        if(sv==0){
          // 白云(旧棉花白云): 屏幕空间方向光照 + 团块alpha调制
          // 自定义颜色 = 光照颜色: vColor.rgb 作为光色tint
          float3 lightColor = max(vColor.rgb, float3(0.15,0.15,0.15));
         float cloudCover=clamp(alpha, 0.0, 1.0);
           alpha=smoothstep(0.06, 0.50, cloudCover);
          // ── 团块亮度调制: perlin在屏幕空间创造角度方向亮度差异 ──
          // 角度方差高的云被分类为"正常棉花白云", 而非椭球
          float2 sp = vLocalPos.xy * 3.0;
          float lumpN1 = perlin3D(float3(sp, vSeed*0.01))*0.5+0.5;
          float lumpN2 = perlin3D(float3(sp*1.7+3.0, vSeed*0.01+7.0))*0.5+0.5;
          float lumpField = lumpN1*0.60 + lumpN2*0.40;
          // carving: 低perlin区域压暗RGB → 角度方向有明暗变化(团块感)
          float lumpCarve = smoothstep(0.20, 0.65, lumpField);
          float lumpMul = lerp(0.30, 1.0, lumpCarve);
          // ── 方向光照 (屏幕空间, roll/pitch完全解耦) ──
          // uLightDir.xy = (roll, pitch) 度数
          //
          // === roll (水平角度): 光源绕图片旋转, 控制亮面方位 ===
          //   0°=左亮, 90°=上亮, 180°=右亮, 270°=下亮, 360°线性过渡
          //   光照方向向量: roll=0°→(-1,0), 90°→(0,1), 180°→(1,0), 270°→(0,-1)
          //
          // === pitch (仰角度): 光照模式, 4个关键角度间线性过渡 ===
          //   0°=正面光: 全亮(均匀照亮, 无方向差异)
          //   90°=侧光: roll控制方向(上方/侧面/下方等)
          //   180°=逆光: 边缘亮(各向异性, 中心暗)
          //   270°=无光: 全暗
          //   原理: 用cos/sin正交分解为4个权重
          //     A=cos(pitch): 正→前亮, 负→逆光
          //     B=sin(pitch): 正→方向光, 负→全暗
           // per-emitter 光照(vEmLight) — 云雾/烟雾同样按归属emitter, 禁per-type聚合
           float4 cloudLightParams = vEmLight;
           float rollRad = cloudLightParams.x * 0.0174533;
           float pitchRad = cloudLightParams.y * 0.0174533;
           float lStr = clamp(cloudLightParams.z, 0.0, 2.0);
           // vLocalPos: 云粒子在单位盒[-2,2]内的屏幕空间坐标 (X右Y上)
           // lp2: Y方向适当拉伸使光照效果更明显
           float2 lp2 = float2(vLocalPos.x, vLocalPos.y * 2.0);
           // ── roll: 2D方向光照向量 ──
           // roll=0°: lightVec=(-1,0)→光源在左→左亮
           // roll=90°: lightVec=(0,1)→光源在上→上亮
           // roll=180°: lightVec=(1,0)→光源在右→右亮
           // roll=270°: lightVec=(0,-1)→光源在下→下亮
           float2 lightVec = float2(-cos(rollRad), sin(rollRad));
           // 方向亮度: 朝光源的像素亮, 背光源的像素暗
           float dirNdl = clamp(dot(lp2, lightVec) * 0.5 + 0.5, 0.0, 1.0);
           // ── pitch: 4状态权重 (cos/sin正交分解) ──
           float pA = cos(pitchRad);
           float pB = sin(pitchRad);
           float frontW = max(0.0, pA);   // 正面光强度: 0°=1(全亮)
           float dirW   = max(0.0, pB);   // 方向光强度: 90°=1(roll控制)
           float rimW   = max(0.0, -pA);  // 逆光边缘强度: 180°=1(边缘亮)
           float darkW  = max(0.0, -pB);  // 全暗强度: 270°=1(全暗)
           // ── 边缘亮度: 离中心越远越亮 (各向异性效应) ──
           float rimFactor = clamp(length(lp2) / 2.8, 0.0, 1.0);
           // ── 综合亮度 [0,1] ──
           // frontW: 全亮 → brightness贡献1.0
           // dirW: 方向光 → brightness贡献dirNdl (0~1, roll控制)
           // rimW: 逆光 → brightness贡献rimFactor (中心暗边缘亮)
           // darkW: 全暗 → 贡献0
           float brightness = frontW * 1.0
                            + dirW * dirNdl
                            + rimW * rimFactor;
           // darkW降低整体亮度: 270°时darkW=1→brightness归零
           brightness *= (1.0 - darkW);
           brightness = clamp(brightness, 0.0, 1.0);
           // ── 亮度→颜色映射 (方向光照) ──
           float3 shadowCol = lightColor * float3(0.50, 0.52, 0.58);
           float3 hiCol = min(lightColor * float3(1.25, 1.20, 1.12), float3(1.35,1.35,1.35));
           float litW = smoothstep(0.10, 0.75, brightness);
           float hiW = pow(smoothstep(0.55, 1.0, brightness), 1.5);
           float3 dirLit = lerp(shadowCol, lightColor, litW);
           dirLit = lerp(dirLit, hiCol, hiW * 0.50);
            // ── 环境光: 全图亮度×环境光系数 ──
            // per-type 环境光系数: 从cloudLightParams.w读取 (= uTypeLight[vType].w)
            // 系数>1部分无视全图亮度(纯白基底): coef=2+全黑图 → 环境光整体≥1
            float ambCoefC = max(cloudLightParams.w, 0.0);
            float3 ambientLit = lightColor * (0.45 + uEnvAmbient * 1.5 * min(ambCoefC, 1.0)
                                            + max(ambCoefC - 1.0, 0.0));
           // ── 最终颜色: 方向光照 × lStr + 环境光 × (1-lStr) ──
           // lStr=0: 纯环境光(均匀照亮, 无方向差异)
           // lStr=1: 方向光照+50%环境光(立体感+底色)
           // lStr=2: 强方向光照(浓烈明暗对比)
           float lMix = clamp(lStr * 0.5, 0.0, 1.0); // lStr 0→0, 1→0.5, 2→1.0
            rgb = lerp(ambientLit, dirLit, lMix);
            rgb *= lerp(0.65, 1.0, lumpMul); // lumpMul: 团块亮度调制
    } else if(sv==2 || sv==3){
     // 蒸气/雾气: 可见但比白云淡 (alpha/亮度双压; 雾气更淡)
     float3 albedo=applyUserColor(float3(1.0,1.0,1.0));
     float energy=clamp(dot(accum, float3(0.333,0.333,0.333))*lifeFade, 0.0, 2.0);
     float cover=clamp(max(alpha*1.05, energy*0.45), 0.0, 1.0);
     float aGate=(sv==3)?0.12:0.08;
     alpha=smoothstep(aGate, 0.42, cover)*((sv==3)?0.55:0.68);
     rgb=albedo;
      } else {
       // 乌云/毒气: 参照白云消除洋葱颜色层次 — rgb 取固有色, alpha 随密度
       // 随机模型用 per-variant 色 (乌云深灰/毒气黄绿)
       float3 albedo;
       if(vAtlasColor!=0){
        if(sv==1)      albedo=float3(0.28,0.30,0.34); // 乌云(旧乌云01)
        else if(sv==4) albedo=float3(0.55,0.85,0.20); // 毒气(旧毒气01)
        else           albedo=float3(1.0,1.0,1.0);
       } else {
        albedo=applyUserColor(float3(1.0,1.0,1.0));
       }
       float cover=clamp(alpha, 0.0, 1.0);
       float aBoost=(sv==4)?1.45:1.25;   // 毒气浓, 乌云稍淡
       alpha=clamp(smoothstep(0.08, 0.52, cover)*aBoost, 0.0, 0.92);
       rgb=albedo;
      }
    } else {
    // === 烟雾后处理: 同云雾水蒸气(sv0/1)路径 ===
    // rgb=固有色(亮), alpha=smoothstep(密度门) — 无0.52压暗/cap黑帽
    // 固有色: 随机模型(vAtlasColor)用 per-variant 色(黑烟炭黑/酸雾黄绿),
    //         自定义色走 applyUserColor → vColor (与 volDensity 的 emitCol 同源)
     int sv=clamp(vTexIdx-122, 0, 9);
     float3 albedo;
     if(vAtlasColor!=0){
      // 随机模型: per-variant 固有色表 (与 volDensity emitCol 同值; #2641新序)
      if(sv==6)       albedo=float3(0.55,0.85,0.20); // 酸雾(旧火山酸雾)
      else if(sv==7)  albedo=float3(0.75,0.73,0.70); // 炊烟
      else if(sv==8)  albedo=float3(0.13,0.12,0.11); // 黑烟(旧浓密黑烟)
      else if(sv==9)  albedo=float3(0.72,0.71,0.70); // 燃香(旧蜡烛余烟)
      else            albedo=float3(1.0,1.0,1.0);    // 热汽(及云组): 白
     } else {
      albedo=applyUserColor(float3(1.0,1.0,1.0));
     }
      if(sv==5){
       // 热汽(旧沸腾水汽): 云雾水蒸气同款 — energy+cover双门
       float energy=clamp(dot(accum, float3(0.333,0.333,0.333))*lifeFade, 0.0, 2.0);
       float cover=clamp(max(alpha*1.05, energy*0.45), 0.0, 1.0);
       alpha=smoothstep(0.08, 0.42, cover)*0.68;
      } else {
       // 酸雾/炊烟/黑烟/燃香: 云雾乌云/毒气同款 — 陡门消洋葱纹
       float cover=clamp(alpha, 0.0, 1.0);
       alpha=clamp(smoothstep(0.08, 0.52, cover)*1.25, 0.0, 0.92);
      }
     // #10077 风主: 烟雾不自发光 — 受发射器光照强度调制 (lStr=1默认恒等,
     // 0=纯环境0.35, 灰尘烟在关光场景随光照变暗); 夜间另经出口×天气光照
     rgb = albedo * lerp(0.35, 1.0, clamp(vEmLight.z, 0.0, 1.0));
    }
  }
 // 云雾/烟雾: 密度滑条统一影响alpha透明度(低=稀薄, 高=浓密), 不碰rgb亮度
 // 放在所有变体后处理之后, 确保不被覆盖
 if(vType==11u||vType==12u){
  float sDensFinal=clamp((vType==11u?uTypeVfx[11].x:uTypeVfx[12].x),0.0,1.5);
  alpha*=lerp(0.30, 1.0, sDensFinal/1.5);
 }
 if(vType==10u)
  alpha=clamp(max(alpha, dot(accum,float3(0.4,0.35,0.1))*0.45*vColor.a*lifeFade*bodyFade),0.0,1.2);
}

// ============================================================================
// mainBody — GLSL main() 主体 (@LUA_INJECT 注入体在标记行处注入, 局部变量
// 同名保留: fs_fish_skin 见 tc/uv/twOff/slotMinV/slotMaxV/rwGate/rwCaust/
// uwDark/uwTint/uB/vB; #2549纸片随机色块原生内联见 col/a)
// ============================================================================
void mainBody(inout float4 fragColor, inout float4 fragUnder)
{
  if(vLifeRatio<=0.0)discard;
 float atmosW = atmosCoverage(vType);
 if(atmosW < 0.002) discard;
    // 固定0.66秒淡入/淡出
    // 淡入: 从透明+小→正常, 持续0.66秒
    // 淡出: 从正常→透明+小, 持续0.66秒
    // 数据来源: vLifeRatio(1=出生→0=死亡), vInitLife(秒), ageT=1-vLifeRatio
    // 原理: ageSec = ageT * initLife, 用0.66秒做smoothstep
    float ageT31 = 1.0 - vLifeRatio;
    float ageSec = ageT31 * max(vInitLife, 0.001);
    float remainSec = vLifeRatio * max(vInitLife, 0.001);
    float birthFade = smoothstep(0.0, 0.66, ageSec);       // 0.66秒淡入
    // 鱼群出生=纯尺寸渐变(VS墙钟1px→全尺寸, 见
    // vs_particle_mesh鱼块birthStamp) — alpha淡入关闭(birthFade恒1):
    // ageSec式在无限寿命(initLife=1e5)+physDeferred期间恒0 → 鱼出图后
    // 隐形数秒; 1px鱼全程可见, 连续长大无闪现。
    // 鱼淡出=0.66s 渐变小+渐透明(VS同步0.66s缩小
    // deathScale); 与通用类型同长。
    float deathFade = smoothstep(0.0, 0.66, remainSec);     // 最后0.66秒淡出
    if(vType==6u){
        birthFade = 1.0;
    }
    // 无限寿命粒子(life不衰减→ratio恒1→birthFade恒0): 豁免淡入。
    // #2605: cs_emit通用无限寿命=1e5(寿命≥29.9顶格, 全类型) — 原阈值1e6
    // 漏掉1e5 → 器物/导入模型/摆放叶族(寿命30)永久隐形(品红二分定位);
    // 阈值放宽到9e4, 与鱼/1e6哨兵同语义: 无限寿命无出生淡入(常驻实体)
    if(vInitLife >= 9e4){
        birthFade = 1.0;
    }
    float endFade = birthFade * deathFade * vNearFade;
 // 体积: 靠 dens 软边界消盒轮廓
 // 雪/雹/雾烟火: 只画朝向相机的壳体(防双层), 射线已从该面射入 → 翻面仍可见
  if(vType==7u||vType==10u||vType==11u||vType==12u||vType==14u||vType==15u){
   // (#2919)vType9闪电槽退役 — 不在体积raymarch列表
   // vType==6为实体鱼群mesh, 不在体积raymarch列表(否则鱼被雾化劫持→暗灰像素)
   if((vType==11u||vType==12u||vType==10u) && !gl_FrontFacing) discard;
  // fix: volBox side faces (+-X/+-Y) project as thin strips under flat ext due to perspFactor
  // gl_FrontFacing=true for these tris so they bypass discard above -> band artifacts
  // Only allow raymarch on +-Z faces where |vLocalPos.z| is dominant component
  if(vType==11u||vType==12u){
   float ax=abs(vLocalPos.x), ay=abs(vLocalPos.y), az=abs(vLocalPos.z);
   if(az < 0.99 || ax >= az || ay >= az) discard;
  }
  float3 rgb; float a;
  volumetricRaymarchAll(rgb,a);
  if(vType==14u||(vType==7u&&vSplash>=0.5&&vSplash<1.5)){
   a*=0.85;
   if(!gl_FrontFacing) a*=0.5;
  } else if(vType==15u || (vType==7u && vSplash>=1.5)){
   a *= gl_FrontFacing ? 0.78 : 0.35;
  }
  a *= atmosW;
   // 云雾/烟雾: 预乘 over — 亮云 rgb 已是固有色, *a 得白软边 (禁止边缘灰 rgb 造成黑圈)
    if(vType==11u||vType==12u){
    // 云雾受昼夜/天气光照 (#10077): 全 sv 变体出口×天气光照色
    // (方向分量已由 VS vEmLight.z×亮度压暗, 此处×全量统一色调与强度;
    //  方向立体分量夜间趋匀 = 夜云观感正确)
    float3 col=clamp(rgb, 0.0, 1.0) * uWeatherLight;
    // 不做alpha dither — 8bit量化带仅~0.4%对比度非洋葱圈主因,
    // IGN dither会在云内部产生可见格纹, 保持纯净输出
    float aOut=clamp(a, 0.0, 1.0);
    if(aOut<0.002)discard;
    fragSet(float4(col*aOut, aOut));
  } else {
   if(a<0.004)discard;
   fragSet(float4(rgb*a, a));
  }
  return;
 }

   #include "type/fs_insect.hlsl"   // 昆虫(type16)+飞鸟(type5): 翅膀贴图/程序化身体/复眼/腿/触角

 float2 uv = vUV;  // 初始化为 mesh 原始 UV, 有 atlas 时重映射
  #include "type/fs_fish.hlsl"    // 鱼群实体 mesh (type6): 锦鲤分区UV/绯盘墨斑/PBR/水下 (含volDensity雪花体积段)
   #include "type/fs_snow.hlsl"   // 雪雹实体 mesh (type8): 雪flake/冰雹/陨石
  #include "type/fs_type2_family.hlsl"  // 气球家族 (#2432): type2 v6-8 材质分支
  #include "type/fs_type17_bubble.hlsl" // 泡泡 (#2432): type17 薄膜干涉虹彩
 if(vTexIdx>=0&&vTexIdx<uAtlasCount){float4 aa=uAtlasUVs[vTexIdx];uv=lerp(aa.xy,aa.zw,uv);}
  // #2515: 显式mip0采样(GL源texture()=无mip链level0语义, 64c56ed88已定atlas
  // 单层mip) — 隐式LOD在部分驱动(WARP)对单mip纹理行为不=level0, 1x1纯色槽
  // (查看器/导入模型无贴图材质组)落异常级=灰黑; 显式钉lod零语义漂移且全驱动一致
  float4 tc=uTextureAtlas.SampleLevel(s0, float3(uv, (vTexIdx>=0&&vTexIdx<uAtlasCount)?(float)uAtlasPages[vTexIdx]:0.0), 0.0);
  float a=tc.a*vColor.a*endFade*atmosW;
   // 纸片深度pass cutout — 不透明材质(a≥0.5)写深度硬遮挡(顺序无关,
   // 防深折V形粒子间bitonic排序翻转闪烁); 淡入淡出/半透明片元不写深度
   if(uPaperDepthPass==1 && a<0.5) discard;
   float3 col;
   float3 albedo = (vAtlasColor==2) ? vColor.rgb : tc.rgb;
    // #2432: 自定义HSL色(vAtlasColor==0)染色进albedo — 保持贴图明暗结构
    // (与下方简单光照路径同公式)。PBR分支(vEmNormal/vEmAniso启用, 导入模型
    // 默认)消费染后albedo; 不染则用户自定义色被贴图原色吞掉(=改色无效根因)
    if(vAtlasColor==0){
        float texLumT = dot(tc.rgb, float3(0.299,0.587,0.114));
        albedo = vColor.rgb * (0.25 + texLumT*0.75);
        albedo = lerp(albedo, tc.rgb * vColor.rgb * 1.8, 0.25);
    }
   if(vAtlasColor!=0){
       col=albedo;
   }else{
      float texLum=dot(tc.rgb,float3(0.299,0.587,0.114));
      col=vColor.rgb*(0.3+texLum*0.7);
      col=lerp(col,tc.rgb*vColor.rgb*1.8,0.25);
  }
   // 叶/瓣等非昆虫实体mesh: 简单光照(master分支方式), 不走PBR
    // vRim掠射角因子与光照参数无关, vLight=0时vRim>0 → 边缘残亮;
    // rim受vLight门控(光照全关→全黑, 同鱼分支lightGate语义)
    float litGateG = smoothstep(0.0, 0.06, vLight);
    // #2432风主令: 各向异性/法线贴图启用时升级PBR着色(鱼/昆虫同源pbrShadeMesh,
    // 导入模型与叶瓣mesh通用); 未启用时保持原简单光照路径零变化
    if(vEmNormal.x > 0.5 || vEmAniso.w > 0.001){
        // #2662: 器物域(behavior18)槽→专用结构化法线槽查表(uSlotNormal,
        // -1=无=导入模型/未注册期回退Perlin噪声路径)
        int artNSlot = -1;
        if(vType == 18u && vTexIdx >= 0 && vTexIdx < uAtlasCount)
            artNSlot = uSlotNormal[vTexIdx];
        col = pbrShadeMeshArt(albedo, uv, vSeed, 30.0, 1.0, 0.55, 0.02, 1.0,
                              artNSlot, vUV)
              * uWeatherLight;
    }
    else if(vAtlasColor!=0){ col=albedo*(vLight+vRim*litGateG)*1.15; }
    else{ float tl=dot(tc.rgb,float3(0.299,0.587,0.114)); col=vColor.rgb*(0.25+tl*0.75)*(vLight+vRim*litGateG); col=lerp(col,tc.rgb*vColor.rgb*2.0,0.3); }
    col*=uWeatherLight; // 叶/瓣/纸片受光×昼夜/天气光照 (#10077; vGlow发光豁免)
    if(vGlow>0.0){col+=tc.rgb*vGlow*0.5;col*=(0.85+vBlink*0.15);}
    // 彩纸屑每片随机色相(#1822→#2549原生内联, 原papers.lua注入迁入) —
    // 必须在col最终赋值(上两行)之后, 否则会被光照赋值覆盖=无效
    // === 彩纸屑每片随机色相+金属光泽(未指定自定义颜色时) ===
    // 随机色相: 红槽38/金39/蓝40; 彩虹41保持渐变; 报纸等其他变体不旋转
    if(vType==3u && vTexIdx>=38 && vTexIdx<=40){
        float hpR = frac(vSeed * 0.0457) * 360.0;
        float3 hsvC = rgb2hsv(col);
        hsvC.x = frac(hsvC.x + hpR / 360.0);
        col = hsv2rgb(hsvC);
    }
    // ★金属光泽(风主#8506): 全彩纸屑变体38-41 — 铝箔/金属彩带质感。
    // 方向高光(per-emitter光方向fsLightDir+视图空间法线) + 广域反光 +
    // 掠射角闪光(翻滚时不同朝向闪烁=金属片特征)
    if(vType==3u && vTexIdx>=38 && vTexIdx<=41){
        float3 Lm = fsLightDir();
        float3 Nm = normalize(vNormalVS);
        if(Nm.z < 0.0) Nm = -Nm;                          // 纸片双面
        float3 Hm = normalize(Lm + float3(0.0, 0.0, 1.0));    // V=(0,0,1)视图空间
        float specM  = pow(max(dot(Nm, Hm), 0.0), 28.0);  // 尖锐镜面高光
        float sheenM = pow(max(dot(Nm, Lm), 0.0), 3.0);   // 广域金属反光
        float glintM = pow(1.0 - abs(Nm.z), 6.0);         // 掠射角边缘闪光
        col += float3(1.0, 0.98, 0.92) * specM * 0.9;
        col += col * sheenM * 0.45;
        col += float3(1.0, 0.99, 0.95) * glintM * 0.35;
    }
    // ★器物破损(#2605风主#12304重做; #12353强度减半): vType==18 —
    // uTypeVfx[18].y滑条0..1 分档(与VS piece位移/缺失、c2碎裂联动):
    // <0.6变脏变旧(污渍+褪色+灰尘), 0.4~渐显裂纹暗线(碎片位移前兆),
    // 0.6+剥落斑露灰暗内层。破口discard已废 — 缺片由VS piece塌缩,
    // 完全碎裂由c2 spawn(母体即亡)。#12353风主令: 变脏程度减半 —
    // 各强度系数×0.5, 空间分布/分档阈值不变。
    if(vType==18u){
        float dmg = clamp(uTypeVfx[18].y, 0.0, 1.0);
        if(dmg > 0.004){
            float uA = vUV.x * 6.2831853;
            // 污渍大块场(u周期) + 细节场; vSeed=每粒子随机相位
            float3 q1 = float3(cos(uA)*2.0, sin(uA)*2.0, vUV.y*4.0 + vSeed*7.31);
            float3 q2 = float3(cos(uA)*4.6, sin(uA)*4.6, vUV.y*9.0 + vSeed*3.77);
            float3 q3 = float3(cos(uA)*9.0, sin(uA)*9.0, vUV.y*16.0 + vSeed*1.91);
            float chunk = perlin3D(q1)*0.5+0.5;
            float fine  = perlin3D(q2)*0.5+0.5;
            float dust  = perlin3D(q3)*0.5+0.5;
            // 局部化分档(dmg↑=污斑面积扩张, 非全场压暗):
            float thG = 1.0 - dmg * 0.85;   // 污斑阈值(dmg=1→0.15)
            float grime = smoothstep(thG, thG + 0.12, chunk);
            float dustM = smoothstep(thG + 0.05, thG + 0.20, dust) * 0.5;
            float dk = grime * (0.09 + dmg * 0.11) + dustM * 0.06;
            col.rgb *= 1.0 - dk;
            // 陈旧褪色(上限20%, 始终可辨本体)
            col.rgb = lerp(col.rgb, col.rgb * float3(0.85, 0.83, 0.80),
                           min(dmg * 0.275, 0.20));
            // 裂纹(0.35起): 细噪声脊线暗线
            float cr = 1.0 - abs(fine*2.0-1.0);
            float crackW = saturate((dmg - 0.35) / 0.25);
            float crack = smoothstep(0.90 - crackW * 0.45, 0.93, cr)
                        * crackW;
            // 剥落斑(0.55起): 露灰暗内层
            float peelW = saturate((dmg - 0.55) / 0.30);
            float peel = smoothstep(1.0 - peelW * 0.30, 1.03, chunk) * peelW;
            col.rgb *= 1.0 - (crack * 0.15 + peel * 0.15);
            col.rgb = lerp(col.rgb, col.rgb * float3(0.55, 0.55, 0.60),
                           saturate(crack * 0.25 + peel * 0.225));
        }
    }
    // Lua注入体扩展公共接点(#2598恢复): papers原生化(#2549)时误删标记行,
    // 第三方扩展(如block-ai方块对抗PBR材质)注入fs_paper_color静默失效。
    // 语义契约不变: col最终赋值之后/透明discard之前, 注入体可覆写col/a
    // (粒子alpha全权, tc.a仅质感)。papers已原生内联不再注册本hook=零冲突。
    // @LUA_INJECT:fs_paper_color
    // 透明discard在彩色处理之后: 可覆写a(粒子alpha全权, tc.a仅质感)
   if(uPaperDepthPass==2){
       // 贴图像素 alpha=0 仍带 RGB（毛片蒙版）。丢掉它们会在壳体上挖洞，内腔露出。
       a=1.0;
   }
    // === #2990 浮体水线: 湿润带 + 吃水清澈度遮挡 ===
    // vFloat.x=像素↔局部波面有符号px距离(+水上/−吃水), w=带宽∝物体尺寸。
    // **沫只画在水面**(见 ocean_shared #2990 接触沫), 模型自身不再叠白沫:
    // 旧版在模型上 `a=max(a,foam)` + 宽带(±79px)+基础沫0.42 → 整个3D模型描出
    // 白色边框(风主截图 w3_15-28-04, #15218)。水线上下改为: 上方湿润变暗、
    // 下方吃水深水色并按清澈度衰减(0=浊水全遮挡吃水段)。
    if(vFloat.w > 0.0 && vFloatX.z > 0.001){
        float bwF = vFloat.w;
        float dWF = vFloat.x;
        float clarF = saturate(vFloatX.w);   // 海洋清澈度(0=浊) — 吃水段被水遮挡
        if(dWF > 0.0)
            col.rgb *= 1.0 - 0.26*saturate(1.0 - dWF/(bwF*0.5));   // 湿润带(贴水线)
        else {
            col.rgb = lerp(col.rgb, float3(0.06, 0.16, 0.20),
                           0.34 + 0.45*(1.0 - clarF));
            a *= lerp(0.06, 1.0, clarF);
        }
    }
   if(a<0.005)discard;
   fragSet(float4(col*a,a));
  }

// ============================================================================
// PSMain — 入口: varying→static全局, 调mainBody, MRT双输出
// (GLSL未写输出的路径输出undefined; DX确定化: 全路径预置0)
// ============================================================================
void PSMain(PsoIn i, bool front : SV_IsFrontFace,
            out float4 oCol : SV_Target0, out float4 oFish : SV_Target1)
{
    vUV=i.vUV; vColor=i.vColor; vTexIdx=i.vTexIdx; vLifeRatio=i.vLifeRatio;
    vGlow=i.vGlow; vLight=i.vLight; vRim=i.vRim; vBlink=i.vBlink;
    vNearFade=i.vNearFade; vType=i.vType; vAtlasColor=i.vAtlasColor;
#ifdef PS_FORCE_TYPE
    // #2597 B2: per-type宿主特化钩子(fs_mesh_fish.hlsl等) — 专批列表由
    // cs_compact保证同类型, vType编译期常量化 → mainBody/volDensity全部
    // type分支前端常量折叠; uber(mega残/体积域各pass)不定义宏零变化
    vType = (uint)PS_FORCE_TYPE;
#endif
    vLocalPos=i.vLocalPos; vNormalVS=i.vNormalVS; vNormalTrueVS=i.vNormalTrueVS;
    vTangentVS=i.vTangentVS; vBitangentVS=i.vBitangentVS; vSplash=i.vSplash;
    vVel=i.vVel; vSeed=i.vSeed; vFishFin=i.vFishFin; vMeshPos=i.vMeshPos;
    vAge=i.vAge; vInitLife=i.vInitLife; vImpact=i.vImpact; vImpactStr=i.vImpactStr;
    vEmLight=i.vEmLight; vEmAniso=i.vEmAniso; vCamPitch=i.vCamPitch;
    vEmNormal=i.vEmNormal; vWindDrv=i.vWindDrv; vWindDir=i.vWindDir;
    vUnder=i.vUnder;
    vFloat=i.vFloat; vFloatX=i.vFloatX;   // #2990 浮体水线接触
    // GL gl_FragCoord.y=底起 vs DX SV_Position.y=顶起 — y翻转成GL等价:
    // fragToImageUv/atmos mask查表(L348-352)/uImgRect底起域(L1520)/鱼折射
    // sUV底起域(L2492)全部与GL逐位一致(#10108云雾mask镜像→错位团块根因)
    gl_FragCoord = float4(i.pos.x, uScreenSize.y - i.pos.y, i.pos.z, i.pos.w);
    gl_FrontFacing = front;

    float4 fragColor  = float4(0.0, 0.0, 0.0, 0.0);
    float4 fragUnder  = float4(0.0, 0.0, 0.0, 0.0);
    mainBody(fragColor, fragUnder);
    oCol = fragColor;
    oFish = fragUnder;
}








