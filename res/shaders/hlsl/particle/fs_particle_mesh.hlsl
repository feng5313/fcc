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
//       float uLtGlow[4];             // xyz=闪电光晕色 w=pad                (reg 778)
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
SamplerState s0 : register(s0);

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
    float3 uLtGlow; float _p4;        // reg 778: 闪电光晕色
    float2 uScreenSize; float uTime; float _p5; // reg 779
    float2 uAtmosCenter; float2 uAtmosDisp;     // reg 780
    float2 uAtmosCosSin; float uNormalStrength; float _p6; // reg 781
    int uAtlasCount; int uSceneUVMode; int uHasScene; int uAtmosMode;             // reg 782
    int uMaskUvLocal; int uUseNormalMap; int uHaloPass; int uPaperDepthPass;      // reg 783
    int uDynTexBase; int3 _p7;                                                    // reg 784
    int4 uTexBaseArr[16];       // reg 785-800: GLSL uniform int uTexBase[64] 按4/reg打包(规范2C)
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
static float4 gl_FragCoord;   // = i.pos (像素中心 (x+0.5,y+0.5), 与GL一致)
static bool  gl_FrontFacing;  // = SV_IsFrontFace

// ── 海洋分层输出 (#9888 MRT): 水上层(直绘) + 水下层(海洋折射源) ──
// 预乘色按 vUnder 权重分写两附件 (各自 over 混合, 数学与单层严格一致);
// 非海洋模式 vUnder≡0 → 水下层恒0, 水上层=旧单层字节等效。
// GLSL fragColor/fragUnder 局部输出变量 → inout 参数(早退return语义一致)
// do-while(0)保证宏在 if(...) fragSet(a); else fragSet(b); 语法下为单条语句
#define fragSet(c) do { float u_fs = clamp(vUnder, 0.0, 1.0); \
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
float3 pbrShadeMesh(float3 baseColor, float2 uv, float seed,
                  float normalFreq, float normalStrength,
                  float roughness, float metallic, float specScale){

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

    // === 程序化法线贴图: Perlin预生成贴图查找 → 微观凹凸(仅高光用) ===
    // N_spec哨兵(-100)=未扰动 → core内部直接用几何法线
    float3 N_spec = float3(-100.0, -100.0, -100.0);
    if(useNormalMap != 0 && normalStrength > 0.001){
        float tileScale = normalFreq / 8.0;
        float2 perlinUV = uv * tileScale + float2(seed * 0.7, seed * 0.3);
        float3 normalSample = uPerlinNormalTex.Sample(s0, perlinUV).rgb;
        float dhdx = normalSample.g * 4.0 - 2.0;  // 解码梯度dx (CPU端/4编码)
        float dhdy = normalSample.b * 4.0 - 2.0;  // 解码梯度dy
        N_spec = geoN + (T * dhdx + B * dhdy) * normalStrength * 0.8;
    }

    // === 共享PBR核心 (BRDF数学单一事实源, 与FBX场景查看器完全同源) ===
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
    return pbrShadeCore(baseColor, N_spec, C);
}
float3 blackbodyApprox(float t){
 t=clamp(t,0.0,1.0);
 float3 c=lerp(float3(0.05,0.0,0.0),float3(0.85,0.08,0.0),smoothstep(0.0,0.28,t));
 c=lerp(c,float3(1.0,0.35,0.02),smoothstep(0.18,0.48,t));
 c=lerp(c,float3(1.0,0.82,0.25),smoothstep(0.40,0.72,t));
 return lerp(c,float3(1.0,0.97,0.88),smoothstep(0.65,1.0,t));
}
float sdSegment(float3 p, float3 a, float3 b){
 float3 pa=p-a, ba=b-a;
 float h=clamp(dot(pa,ba)/max(dot(ba,ba),1e-6),0.0,1.0);
 return length(pa-ba*h);
}
// 3D 动态闪电 — 控制点连续扰动 (禁止固定折线棍)
float3 lightningPtWarp(float3 pt, float along, float tAnim, float seedN, float jag, int sv){
 float crawl=sin(tAnim*18.0-along*12.0+seedN*6.283);
 float crawl2=cos(tAnim*22.0+along*9.0-seedN*4.0);
 float wx=perlin3D(float3(along*5.0,tAnim*1.05,seedN*4.0))*2.0-1.0;
 float wy=perlin3D(float3(along*4.0+1.3,tAnim*1.25,seedN*2.0))*2.0-1.0;
 float wz=perlin3D(float3(along*6.0+2.7,tAnim*1.45,seedN*3.0))*2.0-1.0;
 float amp=jag*(0.40+0.60*along);
 float3 off=float3(wx*amp+crawl*jag*0.14, wy*amp*0.40+crawl2*jag*0.08, wz*amp*0.90+crawl*jag*0.22);
 if(sv==2) off=float3(off.x*1.35, off.y*0.55, off.z*1.05);
 else if(sv==9) off=float3(off.x*0.95, off.y*0.65, off.z*1.25);
 else if(sv==4) off=float3(off.x*1.1, off.y*1.2, off.z*1.4);
 return pt+off;
}
float3 lightningSampleWarp(float3 p, float tAnim, float seedN, float jag){
 return p+float3(
  perlin3D(p*float3(2.6,3.1,2.4)+float3(tAnim*0.55,seedN,0.0)),
  perlin3D(p*float3(2.3,2.7,3.2)+float3(0.0,tAnim*0.65,seedN)),
  perlin3D(p*float3(3.1,2.2,2.6)+float3(seedN,tAnim*0.45,0.0))
 )*jag*0.048-jag*0.024;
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

 if(type==7u && splash<0.5){
  // 雨丝: 速度对齐的极细软胶囊 (非冰柱面片)
  float va=uTypeVfx[7].x;
  float spd=max(length(vVel.xy),40.0);
  // 软胶囊要有 ≥3px 屏宽, 同时保持细长感 (非冰柱)
  float thin=38.0+22.0*va+clamp(spd*0.05,0.0,22.0);
  float r=length(p.xz);
  float body=exp(-r*r*thin);
   float along=(1.0-smoothstep(0.3,1.1,abs(p.y)));
  float tip=exp(-r*r*(thin*1.6))*exp(-pow(abs(abs(p.y)-0.7)*2.8,2.0));
  dens=(body*along*1.6+tip*0.9)*lifeGate;
  dens*=0.88+0.12*volFbm2(volNoiseP(p*float3(7.0,1.6,7.0),vSeed,adv,tSlow*0.25));
  emitCol=applyUserColor(float3(0.85,0.88,0.93))*3.0;
  absorb=dens*0.18;
 } else if((type==7u && splash<1.5) || type==14u){
  // 水花: 皇冠溅射 — 雨落地用雨 VFX; 独立水花用 type14
  float va=(type==7u)?clamp(uTypeVfx[7].z,0.0,1.5):uTypeVfx[14].x;
  float vb=(type==7u)?lerp(0.65,1.1,clamp(uTypeVfx[7].y,0.0,1.5)/1.5):uTypeVfx[14].y;
  float vc=(type==7u)?0.55:uTypeVfx[14].z;
  float t=max(lifeT,0.05);
  float imp=max(clamp(vImpactStr,0.0,2.0), 0.95);
  float scale=1.0;
  float rainAmp=(type==7u)?clamp(0.55+0.7*uTypeVfx[7].z,0.0,1.6):1.0;
  float2 bias=vImpact*(0.10+0.14*imp)*scale;
  float2 pq=float2(p.x, p.z)-bias*t;
  float rad=length(pq);
  float h=p.y;
  float ang=atan2(pq.y, pq.x);
  // 贴地薄垫 (撞击坑)
  float pad=exp(-rad*rad*(5.5/max(scale,0.2)))*exp(-abs(h)*14.0)*0.55*(1.0-t*0.7);
  // 升起的冠环 (Milk crown)
  float crownR=(0.10+t*(0.38+0.28*vc)*imp)*scale;
  float crownH=(0.08+(0.42+0.28*va)*imp*(1.0-t*0.85))*scale;
  float crown=exp(-pow((rad-crownR)*(16.0+10.0*vb)/max(scale,0.2), 2.0));
  crown*=exp(-pow((h-crownH)*7.5, 2.0));
  crown*=smoothstep(-0.05, 0.04, h);
  // 径向溅射柱 (spokes)
  float spokes=0.0;
  int nSp=12;
  for(int s=0;s<12;s++){
   if(s>=nSp)break;
   float a0=(float)s*6.2831853/(float)nSp+vSeed*0.013;
   float dAng=abs(atan2(sin(ang-a0), cos(ang-a0)));
   float spokeR=(0.12+t*(0.55+0.25*vb)*imp)*scale*(0.75+0.25*frac((float)s*0.17+vSeed*0.001));
   float spokeH=(0.10+0.55*imp*(1.0-t)*frac((float)s*0.29+0.11))*scale;
   float wall=exp(-dAng*dAng*(70.0+40.0*vb))*exp(-pow((rad-spokeR)*9.0,2.0));
   wall*=exp(-pow((h-spokeH)*5.5,2.0))*smoothstep(-0.02,0.06,h);
   spokes+=wall;
  }
  // 尖端飞沫珠
  float beads=0.0;
  int nBead=14;
  for(int s=0;s<14;s++){
   if(s>=nBead)break;
   float a0=(float)s*0.4488+vSeed*0.019;
   float2 dir=normalize(float2(cos(a0),sin(a0))+bias*0.35);
   float dropR=(0.18+t*(0.62+0.28*vb)*imp)*scale*(0.55+0.45*frac((float)s*0.23+vSeed*0.001));
   float hz=(0.12+0.55*imp*(1.0-t)*frac((float)s*0.31+0.07))*scale;
   float beadR=0.045*scale*(0.7+0.5*frac((float)s*0.41));
   float bd=exp(-length(float3(pq-dir*dropR, h-hz))/max(beadR,0.02));
   beads+=pow(bd, 1.6);
  }
  float shape=(pad*0.9 + crown*(1.6+0.8*va) + spokes*(1.3+1.1*vb) + beads*(1.1+0.9*vb))*lifeGate;
  // 仅轻软边, 禁止大椭圆抹成水滴团
  shape*=lerp(0.55, 1.0, volSoftBound(p));
  dens=clamp(shape, 0.0, 4.0)*0.42*rainAmp;
  float ndv=clamp(1.0-abs(p.z)*1.05,0.0,1.0);
  float aniso=pow(ndv, 4.0);
  emitCol=applyUserColor(float3(0.03,0.08,0.14)*(0.45+0.55*aniso));
  absorb=dens*0.36;
 } else if(type==15u || (type==7u && splash>=1.5)){
  // 水波: 雨落地相位与独立水波(type15)同 dens / 同 VFX — 形状禁止另改
  float va=uTypeVfx[15].x, vb=uTypeVfx[15].y, vc=uTypeVfx[15].z;
  float rad=length(p.xy);
  float te=max(lifeT,0.08);
  float imp=max(clamp(vImpactStr,0.0,2.0),0.8);
  float rainScale=1.0;
  float rainAmp=(type==7u)?clamp(uTypeVfx[7].z,0.0,1.5):1.0;
  float aAcc=0.0;
  float crest=0.0;
  int rings=2+(int)clamp(va*2.0,0.0,2.0);
  for(int k=0;k<3;k++){
   if(k>=rings)break;
   float ringR=(0.05+te*(0.58+0.32*vc+(float)k*0.13)*imp)*rainScale;
   float atten=exp(-(float)k*0.5)*exp(-te*0.4)*lifeGate;
   float softW=(1.85+1.25*vb)/max(rainScale,0.2);
   float dR=rad-ringR;
   float w=exp(-pow(dR*softW, 2.0));
   float rippleN=0.5+0.5*perlin3D(float3(p.xy*3.2+(float)k*1.7, vSeed*0.01+te*1.8));
   w*=lerp(0.85, 1.1, rippleN);
   aAcc+=w*atten;
   // 脊线更尖: softW*2.8 → 高光带宽远小于水体环 (形状参数勿改, 只靠 STEPS/网格提分辨率)
   crest+=exp(-pow(dR*(softW*2.8), 2.0))*atten*(0.7+0.3*rippleN);
  }
  float hollow=smoothstep(0.012*rainScale, (0.09+0.05*te)*rainScale, rad);
  float zSoft=exp(-abs(p.z)*4.5);
  float shape=aAcc*zSoft*hollow*2.4;
  shape*=volSoftBound(p)*volSoftEllipsoid(p,float3(0.9,0.9,1.55));
  float n=volFbm2(volNoiseP(float3(p.xy*2.0,p.z*1.6),vSeed,float3(0.0,0.0,0.0),tSlow*0.1));
  shape*=0.72+0.28*n;
  dens=shape*0.48*rainAmp;
  float aniso=pow(clamp(1.0-abs(p.z)*1.2,0.0,1.0), 3.5);
  // 仅暗体密度; 白高光只在最终折射 pass (crest 只影响吸收厚薄)
  emitCol=applyUserColor(float3(0.03,0.08,0.13)*(0.45+0.55*aniso));
  absorb=dens*(0.28+0.10*clamp(crest,0.0,1.0));
 } else if(type==9u){
  // ========== 闪电种类 — 3D 动态体积电弧 (禁止固定折线棍) ==========
  // 0云地直闪 1分叉云地 2云间横闪 3珠闪 4面闪
  // 5紫电 6青电 7球闪 8多回击 9蛛网闪
  int sv=clamp(vTexIdx-92, 0, 9);
  float lenCtrl=clamp(uTypeVfx[9].x,0.0,1.5);
  float jagCtrl=clamp(uTypeVfx[9].y,0.0,1.5);
  float forkCtrl=clamp(uTypeVfx[9].z,0.0,1.5);
  float seedN=frac(vSeed*0.013);
  float epoch=floor(uTime*(5.5+(float)sv*1.2)+seedN*17.0);
  float tAnim=uTime*(9.0+(float)sv*2.5)+seedN*40.0+lifeT*4.0;
  float lifePulse=smoothstep(0.0,0.015,vLifeRatio)*smoothstep(0.0,0.18,1.0-vLifeRatio*0.25);
  float flash=lerp(0.72,1.0,vBlink)*lifePulse;
  float jag=(0.12+0.58*jagCtrl)*lerp(0.75,1.35,(float)(sv%3)*0.45);
  float thick=(0.022+0.034*lenCtrl)*lerp(0.88,1.28,(float)((sv/3)%3)*0.4);
  if(sv==3) thick*=0.68;
  if(sv==4) thick*=1.85;
  if(sv==7) thick*=1.55;
  int forks=0;
  if(sv==1||sv==9) forks=2+(int)clamp(forkCtrl*3.0,0.0,4.0);
  else if(sv==0) forks=(int)clamp(forkCtrl*1.5,0.0,2.0);
  else if(sv==5||sv==6) forks=1+(int)clamp(forkCtrl*2.0,0.0,3.0);
  else if(sv==8) forks=3+(int)clamp(forkCtrl*2.0,0.0,3.0);
  float3 colCore=max(vColor.rgb, float3(0.05,0.05,0.05));
  float3 colGlow=(length(uLtGlow)>0.01)?uLtGlow:float3(0.55,0.78,1.0);
  if(sv==5){ colCore=lerp(colCore,float3(0.95,0.85,1.0),0.35); colGlow=lerp(colGlow,float3(0.72,0.40,1.0),0.5); }
  else if(sv==6){ colCore=lerp(colCore,float3(0.85,1.0,0.98),0.35); colGlow=lerp(colGlow,float3(0.25,0.95,0.85),0.5); }
  else if(sv==4){ colCore=lerp(colCore,float3(1.0,0.97,0.90),0.25); }
  else if(sv==7){ colCore=lerp(colCore,float3(1.0,0.95,0.75),0.25); }
  dens=0.0; emitCol=float3(0.0,0.0,0.0); absorb=0.0;
  float3 pAnim=lightningSampleWarp(p, tAnim, seedN, jag);
  if(sv==7){
   // 球闪: 漂移核心 + 旋转螺旋弧 (3D)
   float3 cCenter=float3(sin(tAnim*1.7)*0.10, cos(tAnim*2.1)*0.08, sin(tAnim*1.4)*0.09);
   float dBall=length(pAnim-cCenter)-0.20;
   float coreB=exp(-max(dBall,0.0)*max(dBall,0.0)/(thick*thick*1.1));
   float glowB=exp(-max(dBall+0.14,0.0)/(thick*3.8))*0.58;
   float arcCore=0.0;
   for(int k=0;k<5;k++){
    float ang=tAnim*3.8+(float)k*1.256+seedN*2.0;
    float rr=0.26+0.07*sin(tAnim*4.5+(float)k*1.9);
    float3 prev=cCenter+float3(cos(ang)*rr, -0.22, sin(ang)*rr);
    prev=lightningPtWarp(prev, 0.0, tAnim, seedN, jag*0.7, sv);
    for(int s=1;s<7;s++){
     float u=(float)s/6.0;
     float a2=ang+u*3.14159*1.35;
     float3 cur=cCenter+float3(cos(a2)*rr*(1.0-u*0.25), (u-0.5)*0.55, sin(a2)*rr*(1.0-u*0.25));
     cur=lightningPtWarp(cur, u, tAnim+(float)k*0.4, seedN, jag*0.65, sv);
     float seg=sdSegment(pAnim, prev, cur);
     float pulse=0.55+0.45*sin(tAnim*24.0-u*10.0+(float)k);
     arcCore=max(arcCore, exp(-seg*seg/(thick*thick*pulse*0.48)));
     prev=cur;
    }
   }
   dens=(coreB*1.9+glowB+arcCore*1.25)*lifeGate;
   emitCol=(applyUserColor(colCore)*(coreB*10.0+arcCore*6.0)+applyUserColor(colGlow)*glowB*2.4)*flash;
   absorb=dens*0.03;
  } else if(sv==4){
   // 面闪: 3D 湍流弧网 (非固定 Z 薄片)
   float coreS=0.0, glowS=0.0;
   for(int k=0;k<6;k++){
    float ph=tAnim*1.35+(float)k*1.05+seedN*3.0;
    float3 a=float3(sin(ph)*0.55, 0.35+0.38*sin(ph*0.65), cos(ph*0.85)*0.42);
    float3 b=float3(sin(ph+1.35)*0.72, -0.42+0.12*sin(ph*1.2), cos(ph*0.7+0.8)*0.55);
    a=lightningPtWarp(a, frac(ph*0.2), tAnim, seedN, jag*1.1, sv);
    b=lightningPtWarp(b, frac(ph*0.2+0.5), tAnim+0.6, seedN, jag*1.1, sv);
    float seg=sdSegment(pAnim, a, b);
    float pulse=0.50+0.50*sin(tAnim*19.0+(float)k*2.3);
    coreS=max(coreS, exp(-seg*seg/(thick*thick*pulse*0.62)));
    glowS=max(glowS, exp(-seg/(thick*4.5))*0.50);
   }
   float n=perlin3D(pAnim*3.2+float3(tAnim*0.4,seedN,0.0))*0.5+0.5;
   dens=(coreS*1.6+glowS*0.55)*(0.42+0.58*n)*lifeGate;
   emitCol=applyUserColor(lerp(colGlow,colCore,n))*dens*(5.5+2.0*lenCtrl)*flash;
   absorb=dens*0.02;
  } else {
   const int SEGS=12;
   float coreMax=0.0, glowMax=0.0;
   int strokeCount=(sv==8)?3:1;
   for(int stroke=0;stroke<3;stroke++){
    if(stroke>=strokeCount) break;
    float stOff=(float)stroke*0.41+seedN;
    float stAnim=tAnim+stOff*11.0;
    float stEpoch=epoch+(float)stroke*3.0;
    float stFlash=(sv==8)?smoothstep(0.0,0.12,frac(stAnim*0.65+stOff))*smoothstep(0.55,0.08,frac(stAnim*0.65+stOff)):1.0;
    float3 pts[13];
    if(sv==2){
     pts[0]=float3(-0.95, (seedN-0.5)*0.35, sin(stAnim*0.9)*0.12);
     pts[SEGS]=float3(0.95, (frac(seedN*3.1)-0.5)*0.35, sin(stAnim*1.1+1.0)*0.22);
    } else {
     pts[0]=float3(sin(stAnim*0.35)*0.06, 0.98, cos(stAnim*0.42)*0.05);
     pts[SEGS]=float3((frac(seedN*7.1+stEpoch*0.03)-0.5)*jag*0.38, -0.98, (frac(seedN*3.3+stEpoch*0.05)-0.5)*jag*0.28);
    }
    for(int i=1;i<SEGS;i++) pts[i]=lerp(pts[0],pts[SEGS],(float)i/(float)SEGS);
    for(int iter=0;iter<3;iter++){
     int step=SEGS>>iter; if(step<1)break;
     for(int i=step;i<SEGS;i+=step){
      float h=frac(sin((19.0+(float)i*23.1+seedN*110.0+stEpoch*2.9+(float)iter*9.0)*0.017)*43758.5);
      float h2=frac(sin((7.0+(float)i*41.0+seedN*50.0+stEpoch)*0.023)*24634.1);
      float amp=jag*(0.55/(float)(iter+1))*(0.25+0.75*(float)i/(float)SEGS);
      if(sv==2){ pts[i].y+=(h-0.5)*2.0*amp; pts[i].z+=(h2-0.5)*2.0*amp*0.75; }
      else { pts[i].x+=(h-0.5)*2.0*amp; pts[i].z+=(h2-0.5)*2.0*amp*0.65; }
     }
    }
    for(int i=0;i<=SEGS;i++){
     float along=(float)i/(float)SEGS;
     pts[i]=lightningPtWarp(pts[i], along, stAnim, seedN+stOff*0.17, jag, sv);
    }
    if(sv==3){
     // 珠闪: 光珠沿路径奔跑 (3D 球体, 非静态断线)
     float travel=frac(stAnim*0.38+seedN);
     for(int b=0;b<8;b++){
      if(b>=8) break;
      float bt=frac((float)b*0.125+travel);
      int bi=min((int)(bt*(float)SEGS), SEGS-1);
      float segT=frac(bt*(float)SEGS);
      float3 bp=lerp(pts[bi], pts[bi+1], segT);
      bp=lightningPtWarp(bp, bt, stAnim+(float)b*0.3, seedN, jag*0.85, sv);
      float bd=length(pAnim-bp);
      float pulse=0.65+0.35*sin(stAnim*28.0-(float)b*1.7);
      coreMax=max(coreMax, exp(-bd*bd/(thick*thick*0.42*pulse))*1.35);
      glowMax=max(glowMax, exp(-bd/(thick*3.5))*0.45);
     }
     for(int i=0;i<SEGS;i++){
      float along=((float)i+0.5)/(float)SEGS;
      float beadVis=smoothstep(0.28,0.72,0.5+0.5*sin(along*18.0-stAnim*6.0+seedN*8.0));
      float seg=sdSegment(pAnim, pts[i], pts[i+1]);
      float pulse=0.45+0.55*sin(stAnim*20.0-along*11.0);
      coreMax=max(coreMax, exp(-seg*seg/(thick*thick*pulse*0.55))*beadVis*0.35);
     }
    } else {
     for(int i=0;i<SEGS;i++){
      float along=((float)i+0.5)/(float)SEGS;
      float pulse=0.48+0.52*sin(stAnim*22.0-along*13.0+seedN*2.0);
      float seg=sdSegment(pAnim, pts[i], pts[i+1]);
      coreMax=max(coreMax, exp(-seg*seg/(thick*thick*pulse*0.52))*stFlash);
      glowMax=max(glowMax, exp(-seg/(thick*4.8))*0.52*stFlash);
     }
    }
    if(sv==8 && stroke==0){
     for(int k=0;k<3;k++){
      if(k>=strokeCount) break;
      float ox=((float)k-1.0)*(0.10+0.04*sin(stAnim*2.0+(float)k));
      for(int i=0;i<SEGS;i++){
       float3 a2=pts[i]+float3(ox, sin(stAnim*3.5+(float)i*0.4)*0.04, ox*0.45);
       float3 b2=pts[i+1]+float3(ox, sin(stAnim*3.5+(float)(i+1)*0.4)*0.04, ox*0.45);
       float seg=sdSegment(pAnim, a2, b2);
       float stF=smoothstep(0.0,0.15,frac(stAnim*0.55+(float)k*0.33));
       coreMax=max(coreMax, exp(-seg*seg/(thick*thick*0.58))*stF*0.85);
      }
     }
    }
    float dFork=1e5;
    for(int f=0;f<6;f++){
     if(f>=forks) break;
     float ff=(float)f;
     float h0=frac(sin((41.0+ff*17.0+seedN*70.0+stEpoch)*0.019)*23421.1);
     int bi=clamp(2+(int)(h0*(float)(SEGS-4)),1,SEGS-2);
     float3 fa=pts[bi];
     float side=sign(h0-0.5); if(abs(side)<0.1) side=1.0;
     int fjMax=(sv==9)?5:3;
     for(int j=0;j<5;j++){
      if(j>=fjMax) break;
      float fj=(float)(j+1);
      float hj=frac(sin((55.0+ff*13.0+fj*29.0+seedN*40.0+stEpoch)*0.021)*19283.7);
      float forkPulse=0.55+0.45*sin(stAnim*16.0+ff*2.5+fj*1.1);
      float3 fb;
      if(sv==9)
       fb=fa+float3(side*(0.16+0.38*forkCtrl*forkPulse)*(0.5+0.5*hj), -0.04-0.03*fj+sin(stAnim*5.0+fj)*0.03, (hj-0.5)*jag*0.75);
      else
       fb=fa+float3(side*(0.14+0.32*forkCtrl*forkPulse)*(0.55+0.45*hj), -0.10-0.08*fj, (hj-0.5)*jag*0.45);
      fb=lightningPtWarp(fb, (float)bi/(float)SEGS+fj*0.07, stAnim+ff, seedN, jag*0.9, sv);
      dFork=min(dFork, sdSegment(pAnim, fa, fb));
      fa=fb;
     }
    }
    if(dFork<1e4){
     glowMax=max(glowMax, exp(-dFork/(thick*4.2))*0.48*stFlash);
     coreMax=max(coreMax, exp(-dFork*dFork/(thick*thick*0.62))*0.75*stFlash);
    }
   }
   dens=(coreMax*1.75+glowMax*0.50)*lifeGate;
   emitCol=(applyUserColor(colCore)*coreMax*11.5 + applyUserColor(colGlow)*glowMax*2.5)*flash;
   absorb=dens*0.02;
  }
 } else if(type==10u){
  // ========== 火焰 — 软体积气柱 (禁止角向十字瓣 / 盒面片感) ==========
  // 0篝火 1火炬 2炉火 3野火 4蓝焰 5绿磷 6白热 7余烬 8喷射 9地火丛
  int sv=clamp(vTexIdx-102, 0, 9);
  float fInt=0.55+0.95*uTypeVfx[10].x;
  float fTurb=0.65+1.55*uTypeVfx[10].y;
  float fHeat=0.50+0.80*uTypeVfx[10].z;
  float rise=clamp(max(vVel.y,0.0)/100.0,0.0,1.4);
  float tAnim=uTime*(1.25+0.85*fTurb)+vSeed*0.01;
  float fat=1.0, tall=1.0, coreK=4.5, warp=0.10, tipSoft=0.0, baseSoft=0.0, hollow=0.0, sparse=0.0;
  if(sv==0){ fat=1.55; tall=0.78; coreK=3.2; warp=0.12; }              // 篝火
  else if(sv==1){ fat=0.48; tall=1.70; coreK=11.0; warp=0.05; tipSoft=0.1; } // 火炬
  else if(sv==2){ fat=1.05; tall=0.92; coreK=6.5; warp=0.07; hollow=0.22; tipSoft=0.2; } // 炉火
  else if(sv==3){ fat=1.90; tall=1.10; coreK=2.2; warp=0.18; }              // 野火
  else if(sv==4){ fat=0.72; tall=1.30; coreK=7.5; warp=0.08; }              // 蓝焰
  else if(sv==5){ fat=0.95; tall=1.00; coreK=4.0; warp=0.14; sparse=0.28; } // 绿磷
  else if(sv==6){ fat=0.78; tall=1.10; coreK=7.0; warp=0.05; hollow=0.30; } // 白热
  else if(sv==7){ fat=1.40; tall=0.58; coreK=2.8; warp=0.16; sparse=0.48; baseSoft=0.12; } // 余烬
  else if(sv==8){ fat=0.36; tall=1.95; coreK=18.0; warp=0.03; }             // 喷射
  else { fat=2.15; tall=0.50; coreK=1.9; warp=0.14; tipSoft=0.30; }         // 地火
  warp *= (0.55+0.70*fTurb/2.2);
  float3 pF=p;
  // 上升平流扭曲 — 连续噪声, 禁止 sin(n*ang) 十字瓣
  float3 wp=pF*float3(1.8/fat, 1.2/tall, 1.8/fat)+float3(0.0,-tAnim*0.70,0.0);
  pF.x += (perlin3D(wp+float3(0,3,0))-0.0)*warp*1.1;
  pF.z += (perlin3D(wp+float3(5,0,2))-0.0)*warp*1.1;
  pF.y += (perlin3D(wp+float3(1,7,3))-0.0)*warp*0.35;
  float yN=clamp((pF.y+1.0)*0.5, 0.0, 1.0);
  float rXZ=length(pF.xz);
  // 半径随高度收束的软椭圆柱
  float rad = lerp(0.55*fat, 0.12*fat, pow(yN, 0.75));
  float core = exp(-(rXZ*rXZ)/(max(rad*rad,1e-4)*2.2/max(coreK*0.25,0.5)));
  float body = smoothstep(rad*1.55, rad*0.35, rXZ);
  float env = lerp(body, core, 0.55);
  env *= smoothstep(-0.98+baseSoft, -0.20, pF.y);
  env *= smoothstep(1.08-tipSoft, 0.12+tipSoft*0.4, pF.y);
  // 盒边强衰减 — 消灭立方体面片剪影
  float boxSoft = volSoftBound(p);
  env *= pow(clamp(boxSoft,0.0,1.0), 1.35);
  float3 np=volNoiseP(pF*float3(2.2,1.5,2.2)+float3(0.0,-tAnim*0.55,0.0), vSeed, adv*0.7, 0.0);
  float n=volFbm2(np);
  float n2=perlin3D(np*2.1)*0.5+0.5;
  // 气态明暗: 下限保留连通, 禁止挖成碎十字
  float billow=lerp(0.40, 1.20, pow(smoothstep(0.10,0.75,n), 1.05))*lerp(0.75,1.15,n2);
  if(sparse>0.01) billow*=lerp(1.0-sparse*0.7, 1.0, smoothstep(sparse*0.4, sparse+0.2, n2));
  dens=env*billow*lifeGate;
  dens=clamp(dens*(0.90+0.40*fInt),0.0,1.65);
  dens*=(1.0-hollow*smoothstep(0.08,0.38,length(pF*float3(1.15,0.65,1.15))));
  float temp=clamp((0.20+dens*0.70)*(0.72+0.38*(-pF.y+0.15)+0.18*rise+0.22*core)*fHeat,0.0,0.93);
  float3 bb=fireBody(temp);
  if(sv==4) bb=lerp(float3(0.05,0.18,0.85),float3(0.55,0.85,1.0),temp);
  else if(sv==5) bb=lerp(float3(0.04,0.30,0.06),float3(0.40,0.95,0.30),temp);
  else if(sv==6) bb=lerp(float3(0.9,0.35,0.05),float3(1.0,0.98,0.90),temp);
  else if(sv==7) bb=lerp(float3(0.55,0.12,0.02),float3(1.0,0.45,0.08),temp);
  emitCol=applyUserColor(bb)*(1.6+1.2*fInt);
  absorb=dens*0.12; // 低吸收 → 半透气团, 非实心砖/面片
 } else if(type==11u){
  // 蒸汽/云雾: 各模型形态必须可辨 — 蒸汽细丝 ≠ 白云积云 ≠ 雾气薄纱
  int sv=clamp(vTexIdx-112, 0, 9);
  float sDens=clamp(uTypeVfx[11].x,0.0,1.5);
  float sSoft=clamp(uTypeVfx[11].y,0.0,1.5);
  float eCtrl=clamp(uTypeVfx[11].z,0.0,1.5);
  float eRate=(eCtrl<0.01)?0.0:(eCtrl*eCtrl*1.50);
  float densMul=1.0, absMul=0.55;
  float edgeW=1.0, wispy=0.45;
  int style=3;
  float3 scl=float3(1.0,1.0,1.0);
  float3 albedo=float3(1.0,1.0,1.0);
  bool brightCloud=true;
  // 水汽白云(sv4)/棉花白云(sv5)
  if(sv==0){ // 水蒸气01 — 可见但弱于白云
   densMul=1.30; absMul=0.72; scl=float3(1.12,0.98,1.12);
   edgeW=0.95; wispy=0.60; style=0;
  } else if(sv==1){ // 水蒸气02
   densMul=1.35; absMul=0.74; scl=float3(1.06,1.00,1.06);
   edgeW=1.05; wispy=0.55; style=0;
  } else if(sv==2){ // 毒气01
   densMul=1.40; absMul=0.75; brightCloud=false; albedo=float3(0.55,0.85,0.20);
   edgeW=1.10; wispy=0.40; style=3; scl=float3(1.05,1.00,1.05);
  } else if(sv==3){ // 毒气02
   densMul=1.35; absMul=0.75; brightCloud=false; albedo=float3(0.55,0.30,0.75);
   edgeW=1.15; wispy=0.35; style=3; scl=float3(1.02,1.02,1.02);
   } else if(sv==4){ // 水汽白云 — 饱满圆润棉絮
    densMul=1.25; absMul=1.00; scl=float3(1.05,1.05,1.05);
    edgeW=0.95; wispy=0.60; style=1;
    } else if(sv==5){ // 棉花白云 — 凝实/锐边/立体光照 (style4 专用)
     // densMul 跟随 sSoft(体积滑条): vfxB=0→几乎无云, vfxB=默认(0.85)→正常, vfxB=1.5→浓密
     // 幂曲线 pow(volK,0.4): 低值区快速衰减, 默认值附近保持高密度
     float volK = clamp(sSoft/1.5, 0.0, 1.0);
     densMul = lerp(0.02, 1.40, pow(volK, 0.4));
     absMul=1.05; scl=float3(0.98,1.10,0.98);
     edgeW=0.80; wispy=0.30; style=4;
  } else if(sv==6){ // 乌云01 — 扁平厚重, 水平铺展 (与白云形态对比)
   densMul=1.40; absMul=1.10; brightCloud=false; albedo=float3(0.28,0.30,0.34);
   edgeW=1.25; wispy=0.30; style=1; scl=float3(1.35,0.72,1.35);
  } else if(sv==7){ // 乌云02 — 更扁更厚, 垂落感
   densMul=1.45; absMul=1.15; brightCloud=false; albedo=float3(0.18,0.20,0.24);
   edgeW=1.30; wispy=0.25; style=1; scl=float3(1.40,0.65,1.40);
  } else if(sv==8){ // 雾气01 — 薄于蒸汽, 弱于白云
   densMul=1.15; absMul=0.52; scl=float3(1.00,1.12,1.00);
   edgeW=1.15; wispy=0.40; style=2;
  } else { // 雾气02
   densMul=1.10; absMul=0.48; scl=float3(0.98,1.15,0.98);
   edgeW=1.20; wispy=0.35; style=2;
  }
  float n=0.0;
  // sDens(密度滑条)只影响透明度(absorb), 不碰 densAmt → 禁止滑条改变云团大小
  // densAmt 用固定值, 保证云絮形状/体积不变; sDens 只调 absorb = 更浓/更淡
   dens=volCloudCore(p, scl, densMul, sSoft, eRate, vSeed, edgeW, wispy, style, n)*lifeGate;
  dens=clamp(dens, 0.0, 1.35);
  // 亮云固有色恒定 — 絮状只改 dens/alpha, 禁止边缘把 emit 压黑
   if(brightCloud){
       if(sv==5){
        // 棉花白云: raymarch emitCol 用纯白固有色
        // 自定义颜色(vColor.rgb)已在后处理中作为光照色使用, 这里不重复应用
        emitCol=float3(1.0,1.0,1.0);
       } else {
         emitCol=applyUserColor(float3(1.0,1.0,1.0));
       }
   }
  else emitCol=applyUserColor(albedo);
   // sDens(密度滑条)只影响最终alpha透明度, 不碰 absorb/raymarch深度
   // absorb固定 → 云团形状/大小完全不变; sDens只控制整体稀薄/浓密
   absorb=dens*absMul;
   } else if(type==12u){
    // === 升腾烟系(mesh体积): 参照云雾type11 volCloudCore ===
   // 唯一区别: scl改方形bbox(等轴); eRate由「升腾速度」vfxC(0~10)驱动上升平流
   // 3水蒸气(sv0-2) / 3热雾(sv3-5) / 4烟(sv6-9)
   int sv=clamp(vTexIdx-122, 0, 9);
   float sDens=clamp(uTypeVfx[12].x,0.0,1.5);
   float sSoft=clamp(uTypeVfx[12].y,0.0,1.5);
   // 升腾速度(vfxC 0~10)映射云雾eRate: 0=冻结, 2.0(默认)=缓升, 10=急涌
   float eCtrl=clamp(uTypeVfx[12].z,0.0,10.0);
   float eRate=(eCtrl<0.01)?0.0:(eCtrl*eCtrl*0.05);
   float densMul=1.0, absMul=0.55;
   float edgeW=1.0, wispy=0.45;
   int style=0;
   float3 scl=float3(1.0,1.0,1.0);       // 方形bbox: 等轴 (云雾是扁盒scl.y<1)
   float3 albedo=float3(1.0,1.0,1.0);
    bool brightCloud=true;
    if(sv==0){        // 沸腾水汽: 大团翻滚
     densMul=1.30; absMul=0.72; edgeW=0.95; wispy=0.60; style=5;
     scl=float3(1.10,1.10,1.10);
    } else if(sv==1){ // 温泉水汽: 柔和半透
     densMul=1.35; absMul=0.74; edgeW=1.05; wispy=0.55; style=5;
     scl=float3(1.06,1.06,1.06);
    } else if(sv==2){ // 蒸汽熨斗: 细束
     densMul=1.10; absMul=0.50; edgeW=1.0; wispy=0.60; style=5;
     scl=float3(0.72,0.72,0.72);
    } else if(sv==3){ // 桑拿热雾: 白浊浓密
     densMul=1.25; absMul=1.00; edgeW=0.95; wispy=0.60; style=5;
     scl=float3(1.05,1.05,1.05);
    } else if(sv==4){ // 温泉热雾: 宽展薄层
     densMul=1.25; absMul=1.00; edgeW=0.95; wispy=0.60; style=5;
     scl=float3(1.35,1.35,1.35);
    } else if(sv==5){ // 火山酸雾: 黄绿浓密
     densMul=1.40; absMul=0.75; brightCloud=false; albedo=float3(0.55,0.85,0.20);
     edgeW=1.10; wispy=0.40; style=5;
     scl=float3(1.05,1.05,1.05);
    } else if(sv==6){ // 炊烟袅袅: 细瘦暖灰
     densMul=1.20; absMul=0.50; edgeW=1.0; wispy=0.55; style=5;
     scl=float3(0.66,0.66,0.66); brightCloud=false; albedo=float3(0.75,0.73,0.70);
    } else if(sv==7){ // 浓密黑烟: 粗浓炭黑 (乌云style3同构: 高absorb显暗)
     densMul=1.40; absMul=1.10; brightCloud=false; albedo=float3(0.13,0.12,0.11);
     edgeW=1.10; wispy=0.30; style=5;
     scl=float3(1.10,1.10,1.10);
    } else if(sv==8){ // 香炉青烟: 细瘦青灰
     densMul=1.15; absMul=0.50; edgeW=1.0; wispy=0.55; style=5;
     scl=float3(0.60,0.60,0.60); brightCloud=false; albedo=float3(0.62,0.68,0.64);
    } else {          // 蜡烛余烟: 极细丝缕
     densMul=1.00; absMul=0.42; edgeW=1.0; wispy=0.60; style=5;
     scl=float3(0.44,0.44,0.44); brightCloud=false; albedo=float3(0.72,0.71,0.70);
    }
    float n=0.0;
     dens=volCloudCore(p, scl, densMul, sSoft, eRate, vSeed, edgeW, wispy, style, n)*lifeGate;
   dens=clamp(dens, 0.0, 1.35);
   if(brightCloud){
    emitCol=applyUserColor(float3(1.0,1.0,1.0));
   } else {
    emitCol=applyUserColor(albedo);
   }
   absorb=dens*absMul;

 } else if(type==6u){
  // 雪花: 10种风格 + 特效三轴强驱动
  // va蓬松=臂粗/填充/不透明  vb闪光=亮斑/发光  vc翻滚=图案自旋+Z厚度
  float va=clamp(uTypeVfx[6].x,0.0,1.5);
  float vb=clamp(uTypeVfx[6].y,0.0,1.5);
  float vc=clamp(uTypeVfx[6].z,0.0,1.5);
  int sv=clamp(vTexIdx-62,0,9);
  float r=length(p.xy);
  float ang=atan2(p.y,p.x)+vSeed*0.01 + uTime*(0.15+2.8*vc);
  float a6=snowFold60(ang);
  float hr=snowHexR(ang);
  // 蓬松→更厚; 翻滚→侧视更可见
  float zK=lerp(14.0,4.5,clamp(va/1.5,0.0,1.0))*lerp(1.0,0.55,clamp(vc/1.5,0.0,1.0));
  float zFlat=exp(-abs(p.z)*zK);
  float armW=0.022+0.055*va; // 臂宽随蓬松明显变粗
  float d=0.0;
  float3 snowCol=float3(0.95,0.96,0.98);
  if(sv==0){
   d=snowDendriteArms(r,a6,armW);
   d=max(d,exp(-r*r*(4.0+3.0*va)));
   snowCol=float3(0.96,0.975,0.99);
  } else if(sv==1){
   // 扇形板: 实心板+内部分枝, 无外轮廓亮边
   float plate=pow(max(0.0,1.0-r/(0.78*hr)),0.5)*(0.50+0.35*va);
   d=max(plate*0.55, snowDendriteArms(r,a6,armW*0.7)*plate);
   d=max(d,exp(-r*r*6.0));
   snowCol=float3(0.95,0.97,1.0);
  } else if(sv==2){
   float2 q=p.xy*float2(2.2,0.95); float pr=length(q); float pang=atan2(q.y,q.x);
   float body=pow(max(0.0,1.0-pr/(0.70*snowHexR(pang))),0.65)*(0.7+0.3*va);
   d=max(body,snowSoft(snowFold60(pang)*pr,0.045+0.03*va)*body);
   snowCol=float3(0.94,0.96,0.99);
  } else if(sv==3){
   d=snowDendriteArms(r,a6,armW+0.02);
   float tip=snowSoft(a6*r,0.12)*clamp(1.0-abs(r-0.72)/0.10,0.0,1.0)*0.65;
   d=max(d,tip);
   snowCol=float3(0.97,0.98,1.0);
  } else if(sv==4){
   float aw=0.055+0.04*va;
   d=snowDendriteArms(r,a6,aw);
   d=d>0.22?clamp(d*1.35,0.0,1.0):d*0.4;
   snowCol=float3(1.0,1.0,1.0);
  } else if(sv==5){
   float fluff=pow(clamp(1.0-r/(0.42+0.22*va),0.0,1.0),1.15);
   float stub=pow(snowSoft(a6*r,0.12+0.08*va)*clamp(1.0-r/0.82,0.0,1.0),1.05);
   d=max(fluff,stub);
   snowCol=float3(0.98,0.99,1.0);
  } else if(sv==6){
   // 几何晶: 粗分枝星, 禁止描边六边形框
   d=snowDendriteArms(r,a6,0.040+0.025*va);
   d=d>0.20?clamp(d*1.30,0.0,1.0):d*0.35;
   snowCol=float3(1.0,1.0,1.0);
  } else if(sv==7){
   // 符文晶: 辉光分枝+芯, 无外框/符环
   d=snowDendriteArms(r,a6,armW);
   float glow=exp(-r*r*5.0)*(0.55+0.3*vb);
   d=max(d,max(clamp(1.0-r/0.14,0.0,1.0),glow));
   snowCol=lerp(float3(0.75,0.92,1.0),float3(0.55,0.95,1.0),clamp(glow+vb*0.3,0.0,1.0));
  } else if(sv==8){
   for(int i=0;i<6;i++){
    float a0=(float)i*1.0471976;
    float sa=ang-a0-r*2.6; sa=glMod(sa+3.14159265,6.2831853)-3.14159265;
    d=max(d,snowSoft(abs(sa)*r,armW+0.02)*clamp(1.0-r/0.88,0.0,1.0));
   }
   d=max(d,snowDendriteArms(r,snowFold60(ang+r*2.6),armW*0.55)*0.55);
   d=max(d,exp(-r*r*6.0));
   float hs=0.5+0.5*sin(ang*3.0+r*4.0);
   snowCol=lerp(float3(0.55,0.75,1.0),float3(0.85,0.55,1.0),hs);
  } else {
   for(int layer=0;layer<3;layer++){
    float pa=snowFold60(ang+(float)layer*0.15);
    d=max(d,snowDendriteArms(r,pa,0.040-(float)layer*0.008)*(1.0-(float)layer*0.12));
   }
   d=max(d,exp(-r*r*6.5));
   float hue=frac(ang/6.2831853+r*0.2+0.55);
   float3 prism=0.5+0.5*cos(6.2831853*(hue+float3(0.0,0.33,0.67)));
   snowCol=lerp(float3(0.95,0.97,1.0),prism,0.35+0.25*vb);
  }
  // 蓬松 → 整体密度/不透明; 闪光 → 亮斑
  float densMul=0.85+1.1*va;
  dens=d*zFlat*(1.0-smoothstep(0.55,0.92,r))*volSoftBound(p)*lifeGate*densMul;
  float n=volFbm2(volNoiseP(p*4.5,vSeed,float3(0.0,0.0,0.0),tSlow*(0.1+0.5*vc)));
  float spark=pow(max(n,0.0),lerp(8.0,3.5,clamp(vb/1.5,0.0,1.0)))*vb*(0.55+0.9*vb)*zFlat*volSoftBound(p);
  dens=clamp(dens+spark,0.0,1.8);
  emitCol=applyUserColor(snowCol)*(1.4+1.2*vb+0.35*va);
  absorb=dens*(0.22+0.18*va); // 更易积不透明
 } else {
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
 else if(vType==9u) STEPS=20; // 电弧防断线
 else if(vType==10u) STEPS=16;
  else if(vType==11u) STEPS=12;
   else if(vType==12u) STEPS=10; // 等轴盒+0.92球early-out后10步保守; 固定位置10团垂直链完全重叠是成本主源
 else if(vType==15u || (vType==7u && vSplash>=1.5)) STEPS=18;
 else if(vType==14u || (vType==7u && vSplash>=0.5 && vSplash<1.5)) STEPS=14;
 float stepLen=path/(float)STEPS;
 float3 accum=float3(0.0,0.0,0.0); float transm=1.0;
 float peakDens=0.0; float softAccum=0.0;
 float3 Ldir=normalize(float3(0.3,0.85,0.35));
 float emitGain=2.4;
 if(vType==11u){
  int svG=clamp(vTexIdx-112, 0, 9);
  // 白云再×1.5; 蒸汽×3; 雾气×2
  if(svG==5) emitGain=2.475*1.8;        // 棉花白云: 更亮更凝实
  else if(svG==4) emitGain=2.475*1.2;   // 水汽白云: 柔和
  else if(svG==2||svG==3) emitGain=2.20;
  else if(svG>=8) emitGain=1.35*2.0; // 雾气
  else emitGain=1.45*3.0; // 水蒸气
 }
   if(vType==12u){
    int svG=clamp(vTexIdx-122, 0, 9);
    if(svG<=2) emitGain=2.9;              // 水蒸气(0-2): 明亮通透
    else if(svG<=4) emitGain=2.5;         // 热雾(3-4): 柔白明亮
    else if(svG==5) emitGain=2.0;         // 火山酸雾: 浓重偏暗
    else if(svG==7) emitGain=2.0;         // 浓密黑烟: 低albedo靠高absorb显暗
    else emitGain=1.9;                    // 炊烟/青烟/蜡烛: 中等通透
   }
 if(vType==9u) emitGain=3.2;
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
  bool slim=(vType==7u&&vSplash<0.5)||vType==9u||vType==6u;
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
  if(vType==9u) eg=3.4;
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
  float bodyFade=(vType==11u||vType==12u||vType==10u||vType==9u)
   ? ((vType==11u||vType==12u) ? smoothstep(0.0005,0.007,od) : smoothstep(d0,d1,peakDens))
   : smoothstep(d0,d1,peakDens)*smoothstep(0.01,0.25,softAccum);
  float rgbCap=(vType==11u)?1.65:1.8;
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
   h=cover*(exp(-pow((rad-crownR)*10.0,2.0))*0.85 + exp(-rad*rad*3.0)*0.25);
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
  if(vType==11u){
   int sv=clamp(vTexIdx-112, 0, 9);
       if(sv==5){
         // 棉花白云: 屏幕空间方向光照 + 团块alpha调制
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
       } else if(sv==4){
     float3 albedo=applyUserColor(float3(1.0,1.0,1.0));
     float cover=clamp(alpha, 0.0, 1.0);
     alpha=smoothstep(0.10, 0.55, cover);
     rgb=albedo;
   } else if(sv==0 || sv==1 || sv>=8){
    // 水蒸气/雾气: 可见但比白云淡 (alpha/亮度双压)
    float3 albedo=applyUserColor(float3(1.0,1.0,1.0));
    float energy=clamp(dot(accum, float3(0.333,0.333,0.333))*lifeFade, 0.0, 2.0);
    float cover=clamp(max(alpha*1.05, energy*0.45), 0.0, 1.0);
    float aGate=(sv>=8)?0.12:0.08;
    alpha=smoothstep(aGate, 0.42, cover)*((sv>=8)?0.55:0.68);
    rgb=albedo;
     } else {
      // 毒气/乌云: 参照白云消除洋葱颜色层次 — rgb 取固有色, alpha 随密度
      // 随机模型用 per-variant 色 (乌云深灰/毒气色)
      float3 albedo;
      if(vAtlasColor!=0){
       if(sv==2)      albedo=float3(0.55,0.85,0.20); // 毒气01
       else if(sv==3) albedo=float3(0.55,0.30,0.75); // 毒气02
       else if(sv==6) albedo=float3(0.28,0.30,0.34); // 乌云01
       else if(sv==7) albedo=float3(0.18,0.20,0.24); // 乌云02
       else           albedo=float3(1.0,1.0,1.0);
      } else {
       albedo=applyUserColor(float3(1.0,1.0,1.0));
      }
      float cover=clamp(alpha, 0.0, 1.0);
      float aBoost=(sv==2||sv==3)?1.45:1.25;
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
     // 随机模型: per-variant 固有色表 (与 volDensity emitCol 同值)
     if(sv==5)       albedo=float3(0.55,0.85,0.20); // 火山酸雾
     else if(sv==6)  albedo=float3(0.75,0.73,0.70); // 炊烟袅袅
     else if(sv==7)  albedo=float3(0.13,0.12,0.11); // 浓密黑烟
     else if(sv==8)  albedo=float3(0.62,0.68,0.64); // 香炉青烟
     else if(sv==9)  albedo=float3(0.72,0.71,0.70); // 蜡烛余烟
     else            albedo=float3(1.0,1.0,1.0);            // 水蒸气/热雾: 白
    } else {
     albedo=applyUserColor(float3(1.0,1.0,1.0));
    }
     if(sv<=2){
      // 水蒸气(sv0-2): 云雾水蒸气同款 — energy+cover双门
      float energy=clamp(dot(accum, float3(0.333,0.333,0.333))*lifeFade, 0.0, 2.0);
      float cover=clamp(max(alpha*1.05, energy*0.45), 0.0, 1.0);
      alpha=smoothstep(0.08, 0.42, cover)*0.68;
     } else {
      // 热雾(sv3-5)/烟(sv6-9): 云雾乌云/毒气同款 — 陡门消洋葱纹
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
 if(vType==9u){
  alpha=clamp(max(alpha, length(accum)*0.55*vColor.a*lifeFade*bodyFade),0.0,1.4);
  rgb*=lerp(0.55,1.0,clamp(alpha*1.2,0.0,1.0));
 }
 if(vType==10u)
  alpha=clamp(max(alpha, dot(accum,float3(0.4,0.35,0.1))*0.45*vColor.a*lifeFade*bodyFade),0.0,1.2);
}

// ============================================================================
// mainBody — GLSL main() 主体 (@LUA_INJECT 注入体在标记行处注入, 局部变量
// 同名保留: fs_fish_skin 见 tc/uv/twOff/slotMinV/slotMaxV/rwGate/rwCaust/
// uwDark/uwTint/uB/vB; fs_paper_color 见 col/a)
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
    // 无限寿命粒子(life不衰减→ratio恒1→birthFade恒0): 豁免淡入
    if(vInitLife >= 1e6){
        birthFade = 1.0;
    }
    float endFade = birthFade * deathFade * vNearFade;
 // 体积: 靠 dens 软边界消盒轮廓
 // 雪/雹/雾烟火: 只画朝向相机的壳体(防双层), 射线已从该面射入 → 翻面仍可见
  if(vType==7u||vType==9u||vType==10u||vType==11u||vType==12u||vType==14u||vType==15u){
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
   // 闪电: 非预乘, 配合 SRC_ALPHA,ONE 只乘一次 a
   if(vType==9u) fragSet(float4(rgb * atmosW, clamp(a,0.0,1.0)));
   else fragSet(float4(rgb*a, a));
  }
  return;
 }

   // 昆虫: 翅膀采样贴图, 身体程序化着色
   // 飞鸟(type5)完全复用凤蝶(isv==1)的 pixel shader (同一套贴图处理 + pbrShadeMesh + 发射器光照)
   if(vType==16u || vType==5u){
    float utag = vUV.x;
    int isv = (vType==5u) ? 1 : clamp(vTexIdx - uTexBase(16), 0, 9);  // 槽位查表

    // === 光晕溢出pass: isv>=8 输出halo色 (放大mesh已在VS处理) ===
    if(uHaloPass == 1){
        if(isv >= 8 && utag < 2.25){
            float wingFu = frac(utag);
            // halo色: 跟随昆虫自定义色 (保持饱和度)
            float3 haloC = (length(vColor.rgb) > 0.01) ? vColor.rgb : float3(0.5, 0.3, 0.9);
            // 到mesh边缘的衰减: mesh放大1.4x, 新边缘在UV中心距离dc≈1.4处
            // 光晕从中心向四周柔和扩散到mesh外 (smoothstep上界必须≥放大倍数)
            float dc = length(float2(wingFu - 0.5, vUV.y - 0.5) * 2.0);
            // 宽衰减曲线: 中心亮, 向边缘平滑淡出到mesh外 (覆盖放大后整个范围)
            // 注: 反序edge0>edge1是GLSL/HLSL规范双双未定义行为(实测fxc按公式
            // 展开数学正确, 部分驱动恒0), 统一规范化为升序恒等式: 1-smoothstep(b,a,x)
            float haloF = exp(-dc * dc * 0.5) * (1.0 - smoothstep(0.05, 1.6, dc));
            // 时间呼吸
            haloF *= (0.75 + 0.25 * sin(uTime * 2.0 + vSeed * 0.3));
            // 光晕亮度受vGlow控制
            float gs = clamp(vGlow, 0.0, 1.5);
            float3 rgb = haloC * haloF * (0.55 + gs * 0.45);
            // alpha提高50%(保证光晕可见)
            float a = haloF * (0.25 + gs * 0.18) * 1.5;
            if(a < 0.005) discard;
            // (发光光晕不乘昼夜/天气光照 — 自发光体 #10077 风主裁决)
            // glow加色(SRC_ALPHA,ONE): 输出非预乘, SrcBlend自动乘a; alpha零回写
            fragSet(float4(rgb, a));
            return;
        }
        // 非发光昆虫或身体部分: halo pass跳过
        discard;
        return;
    }

     if(utag < (vType==5u ? 2.0 : 2.25)){
      // 甲虫后翅: 透明膜翅, 不采样鞘翅贴图
      bool isBeetleHind = (isv == 5 && utag >= 1.0);
      if(isBeetleHind){
       // 程序化膜翅: 透明+翅脉+翅膀轮廓
       float wingU = frac(utag);
       float wingV = vUV.y;
       // 翅膀轮廓: 椭圆形收窄(翅根窄→中段宽→翅尖窄), 雕刻掉矩形边角
       float peakUx = 0.25;
       float halfWidth;
       if(wingU <= peakUx){
            float t = wingU / peakUx;
            float omt = 1.0 - t;
            halfWidth = sqrt(max(0.0, 1.0 - omt*omt));
       } else {
            float t = (wingU - peakUx) / (1.0 - peakUx);
            halfWidth = sqrt(max(0.0, 1.0 - t*t));
       }
       halfWidth *= 0.40; // 甲虫膜翅较窄
       float mid = 0.5;
        float upperEdge = mid + halfWidth * 0.30;  // 上缘(朝头): 平直
        float lowerEdge = mid - halfWidth * 0.70;  // 下缘(朝尾): 凸出
       float shapeA = 1.0;
       if(wingV > upperEdge || wingV < lowerEdge) shapeA = 0.0;
       else {
            float dEdge = min(wingV - lowerEdge, upperEdge - wingV);
            shapeA = smoothstep(0.0, 0.04, dEdge);
       }
       // 翅脉: 从翅根放射状
       float vein = 0.0;
       for(int k=0;k<10;k++){
            float frac = (float)k/9.0;
            float rootY = mid + (frac-0.5)*0.12;
            float tipY = 0.02 + frac*0.96;
            float bend = sin((float)k*1.7) * 0.05;
            float veinY = lerp(rootY, tipY, wingU) + bend*wingU;
            float d = abs(wingV - veinY);
            float thick = 0.008 * (1.0 - wingU*0.4);
            if(d < thick) vein = max(vein, 1.0 - d/thick);
       }
       // 横脉
       for(int k=0;k<4;k++){
            float crossX = 0.2 + (float)k*0.18;
            float dx = abs(wingU - crossX);
            if(dx < 0.006) vein = max(vein, (1.0 - dx/0.006)*0.5);
       }
       float a = shapeA * (0.35 + 0.10*wingU) * vColor.a * endFade * atmosW;
        float3 col = float3(0.80, 0.82, 0.75) * (1.0 - vein*0.5);
         col = pbrShadeMesh(col, float2(wingU, wingV), vSeed, 30.0, 1.0, 0.35, 0.0, 0.4);
         if(vAtlasColor == 0) col = lerp(col, vColor.rgb*0.8, 0.3);
         a *= (1.0 - vein*0.15);
         if(a < 0.005) discard;
         col *= uWeatherLight; // 甲虫膜翅×昼夜/天气光照 (#10077)
         fragSet(float4(col*a, a));
       return;
       }
         // === 翅膀贴图采样: 飞鸟走 TEX_FLY_BASE; 凤蝶等走内嵌PNG slot ===
         float wingFu = (vType==5u) ? clamp(utag * 0.5, 0.0, 0.999) : frac(utag);
         bool isHindWing = (utag >= 1.0);
         bool useEmbeddedLayout = (vType!=5u) && (isv==0 || isv==1 || isv==2 || isv==3 || isv==8);
         float2 wingUV = float2(wingFu, vUV.y);
         float4 tc = float4(1.0,1.0,1.0,1.0);
         int sampleTexIdx = vTexIdx;
         if(useEmbeddedLayout) {
             // 闪蝶(0)/炫彩蝶(8)共用粉蝶PNG; 前翅/后翅各一张原图
             int uvSv = (isv==0 || isv==8) ? 2 : isv;
             int wingSlot;
             if(uvSv==1) wingSlot = isHindWing ? 159 : 160;      // swallow hind/fore
             else if(uvSv==2) wingSlot = isHindWing ? 161 : 162; // pierid hind/fore
             else wingSlot = isHindWing ? 163 : 164;             // monarch hind/fore
             if(wingSlot>=0 && wingSlot<uAtlasCount){
                 float4 wa = uAtlasUVs[wingSlot];
                 if(wa.z > wa.x && wa.w > wa.y) sampleTexIdx = wingSlot;
             }
         }
         if(sampleTexIdx>=0 && sampleTexIdx<uAtlasCount){
          float4 aa = uAtlasUVs[sampleTexIdx];
          float2 auv = lerp(aa.xy, aa.zw, wingUV);
          // 分页atlas层=页号
          tc = uTextureAtlas.Sample(s0, float3(auv, (float)uAtlasPages[sampleTexIdx]));
         }
         // ====================================================================
         // 豆娘(isv==7): 翅膀与身体同色, 默认50%透明度, 支持自定义颜色+透明度
         // 需求: 豆娘翅膀应该和身体同色, 50%透明度
         // vAtlasColor==1(默认/随机模型): 用身体金属色, alpha=0.5
         // vAtlasColor==0(自定义颜色): 用vColor.rgb作翅膀色, alpha=vColor.a(用户控制)
         // ====================================================================
         float wingU = wingFu;
         float3 col;
         float a;
         float customTexLum = 1.0; // 自定义颜色模式: pbrShadeMesh后乘的纹理亮度
         if(isv == 7){
             float texLum = dot(tc.rgb, float3(0.299, 0.587, 0.114));
             // 翅膀形状: 程序化椭圆形轮廓(与甲虫膜翅类似), 避免依赖低alpha贴图
             // 椭圆形: 翅根窄→0.25处最宽→翅尖收窄
             float peakUx = 0.25;
             float hw;
             if(wingFu <= peakUx){
                 float t = wingFu / peakUx;
                 float omt = 1.0 - t;
                 hw = sqrt(max(0.0, 1.0 - omt*omt));
             } else {
                 float t = (wingFu - peakUx) / (1.0 - peakUx);
                 hw = sqrt(max(0.0, 1.0 - t*t));
             }
             hw *= 0.20; // 豆娘: 极窄长翅
             float wmid = 0.5;
             float wUpper = wmid + hw * 0.50;
             float wLower = wmid - hw * 0.50;
             float shapeA = 1.0;
             if(vUV.y > wUpper || vUV.y < wLower) { discard; }
             else {
                 float dEdge = min(vUV.y - wLower, wUpper - vUV.y);
                 shapeA = smoothstep(0.0, 0.05, dEdge);
             }
             // 翅脉: 从翅根放射状 (与甲虫类似但更密集)
             float vein = 0.0;
             for(int k=0;k<12;k++){
                 float frac = (float)k/11.0;
                 float rootY = wmid + (frac-0.5)*0.06;
                 float tipY = 0.02 + frac*0.96;
                 float veinY = lerp(rootY, tipY, wingFu);
                 float d = abs(vUV.y - veinY);
                 float thick = 0.006 * (1.0 - wingFu*0.3);
                 if(d < thick) vein = max(vein, 1.0 - d/thick);
             }
             if(vAtlasColor != 0){
                 // 默认模式: 身体色 (与body FS一致 bh=195°+bodyPos*30°)
                 float bodyHue = (195.0 + wingFu * 30.0) / 360.0;
                 col = fshsl(bodyHue, 0.65, 0.30 + texLum * 0.25);
                 col *= (0.75 + texLum * 0.45);
                 col *= (1.0 - vein*0.4);
                 // 默认50%透明度 × 翅膀形状
                 a = 0.50 * shapeA * endFade * atmosW;
             } else {
                 // 自定义颜色模式: 与其他昆虫一致 — vColor.rgb经过pbrShadeMesh后乘纹理亮度×2
                 customTexLum = texLum;
                 col = vColor.rgb;
                 col *= (1.0 - vein*0.4);
                 a = vColor.a * shapeA * endFade * atmosW;
             }
             if(a < 0.005) discard;
         } else {
         a = tc.a * vColor.a * endFade * atmosW;
         if(a < 0.005) discard;
         // ====================================================================
         // 闪蝶(isv==0): 蓝色金属结构色 + 强绿色各向异性
         // ====================================================================
         if(isv == 0 && vAtlasColor != 0){
             float lum = dot(tc.rgb, float3(0.299, 0.587, 0.114));
             float aniso = pow(abs(vUV.y - 0.5) * 2.0, 2.5);
             float centerHi = pow(1.0 - abs(vUV.y - 0.5) * 2.0, 1.5);
             float tipGlow = smoothstep(0.3, 0.9, wingU);
             // 默认模式: 蓝色金属结构色 + 绿色各向异性高光
             float3 morphoBase = float3(0.08, 0.32, 0.62) * (0.6 + lum * 0.8);
             float3 anisoColor = float3(0.10, 0.85, 0.45);
             morphoBase += anisoColor * aniso * 0.7;
             morphoBase += float3(0.05, 0.15, 0.35) * centerHi * 0.5;
             morphoBase += float3(0.02, 0.08, 0.15) * tipGlow * centerHi * 0.4;
             col = morphoBase;
         }
         // ====================================================================
         // 炫彩蝶(isv==8): 用户色基础 + 光晕溢出 (specialGlowHalo)
         // ====================================================================
         else if(isv == 8){
             // 炫彩蝶默认颜色(紫色C834F5)已在 mesh VS 中写入 vColor(vTexIdx==156 且 hue<0),
             // 此处 userCol 直接取 vColor, 后续 worley 眩光/光晕自动继承紫色
             // === 用户颜色: 精确提取色相/饱和度 (跟随自定义色, 不偏移) ===
             float3 userCol = vColor.rgb;
             float userMax = max(userCol.r, max(userCol.g, userCol.b));
             float userMin = min(userCol.r, min(userCol.g, userCol.b));
             float userH = 0.0;
             float userSat = 0.0;
             if(userMax - userMin > 0.001){
                 float d = userMax - userMin;
                 if(userMax == userCol.r) userH = glMod((userCol.g-userCol.b)/d, 6.0);
                 else if(userMax == userCol.g) userH = (userCol.b-userCol.r)/d + 2.0;
                 else userH = (userCol.r-userCol.g)/d + 4.0;
                 userH /= 6.0;
                 userSat = d / max(userMax, 0.001);
             }
             float span = abs(vUV.y - 0.5) * 2.0;

             // === worley基础色: 直接用userCol, 不做乘法压暗 ===
             col = userCol;

             // === 光晕在pbrShadeMesh之后统一处理 (见下方 specialGlowHalo) ===
         }
         // ====================================================================
         // 小精灵(isv==9): 柔光翅面 + 光晕发光溢出
         // ====================================================================
         else if(isv == 9){
             float3 texCol = tc.rgb;
             float lum = dot(texCol, float3(0.299, 0.587, 0.114));
             float texDetail = lum;
             float span9 = abs(vUV.y - 0.5) * 2.0;
             float glowStr9 = max(vGlow, 0.0);

             if(vAtlasColor != 0){
                 // 默认模式: 纹理直通 + 增强亮度
                 col = texCol;
                 col = lerp(float3(lum,lum,lum), col, 1.03);
                 col = (col - 0.5) * 1.02 + 0.5;
                 col = clamp(col, 0.0, 1.0);
                 float rootDark = smoothstep(0.0, 0.15, wingU);
                 col *= (0.75 + rootDark * 0.25);
                 float lit = lerp(0.95, 1.05, (1.0 - span9) * (0.5 + wingU * 0.5));
                 col *= lit;
             } else {
                 customTexLum = lum;
                 col = vColor.rgb;
             }

             // 纹理细节叠加
             col *= (0.82 + texDetail * 0.36);

             // === 光晕在pbrShadeMesh之后统一处理 (见下方 specialGlowHalo) ===
         }
         // ====================================================================
         // 其他昆虫: 原有逻辑 (贴图直通 或 自定义颜色)
         // ====================================================================
         else if(vAtlasColor != 0){
             col = tc.rgb;
             float lum = dot(col, float3(0.299, 0.587, 0.114));
             col = lerp(float3(lum,lum,lum), col, 1.03);
             col = (col - 0.5) * 1.02 + 0.5;
             col = clamp(col, 0.0, 1.0);
             float rootDark = smoothstep(0.0, 0.15, wingU);
             col *= (0.75 + rootDark * 0.25);
             float lit = lerp(0.95, 1.05, (1.0 - abs(vUV.y - 0.5)) * (0.5 + wingU * 0.5));
             col *= lit;
             bool isTransparent = (isv==4 || isv==6 || isv==7);
             if(isTransparent){
                 float edgeFade = pow(abs(vUV.y - 0.5) * 2.0, 3.0);
                 col += float3(0.20, 0.25, 0.30) * edgeFade * 0.15;
             }
             if(isv == 5){ // 甲虫金属光泽
                 float metalGloss = pow(1.0 - abs(vUV.y - 0.5) * 2.0, 3.0);
                 col += float3(0.15, 0.20, 0.12) * metalGloss * 0.4;
             }
         } else {
             // 自定义颜色模式 — 每像素乘以纹理亮度
             // 先保存texLum, pbrShadeMesh后再乘(避免双重压暗)
             customTexLum = dot(tc.rgb, float3(0.299, 0.587, 0.114));
             col = vColor.rgb;
         }
         } // end else (非豆娘)
         // === Per-pixel normal map params ===
         float nFreq=120.0, nStr=1.0, rough=0.45, metal=0.0, spec=0.3;
         if(isv==0){ rough=0.20; metal=0.7; spec=0.7; nFreq=160.0; }
         else if(isv==5){ rough=0.22; metal=0.6; spec=0.6; nFreq=100.0; }
         else if(isv==6||isv==7){ rough=0.30; spec=0.5; nFreq=140.0; }
         else if(isv==4){ rough=0.45; spec=0.25; nFreq=110.0; }
         else if(isv==8){ rough=0.15; metal=0.3; spec=0.8; nFreq=150.0; }
         else if(isv==9){ rough=0.35; nFreq=150.0; }
         else if(vAtlasColor != 0) { nFreq=140.0; }
         else { spec=0.15; rough=0.55; nFreq=120.0; }
         // 自定义颜色模式: 翅膀用与身体一致的pbrShadeMesh参数, 避免亮度过低
         // 炫彩蝶/小精灵(isv>=8)例外: 已各自设置了正确的材质参数
         if(vAtlasColor == 0 && isv < 8){ nFreq=35.0; nStr=0.8; rough=0.50; metal=0.0; spec=0.15; }
         // isv>=8: 回到pbrShadeMesh (完整法线贴图+各向异性+PBR)
         // worley眩光在shading之后用mix叠加
         col = pbrShadeMesh(col, wingUV, vSeed, nFreq, nStr, rough, metal, spec);

         // worley眩光流动: mix叠加在PBR着色之后
         if(isv == 8){
             float2 wingPos = float2(wingU, vUV.y) * 5.0;
             float2 wor1 = worley2D(wingPos + float2(uTime * 2.0, uTime * 1.2), 1.0);
             float2 wor2 = worley2D(wingPos * 1.6 + float2(-uTime * 1.5, uTime * 2.0) + 7.0, 1.0);
              float worFlow = pow(1.0 - smoothstep(0.0, 0.50, wor1.x), 1.5) * 0.6
                            + pow(1.0 - smoothstep(0.0, 0.50, wor2.x), 1.5) * 0.4;
             // mix: 眩光处向更亮的vColor混合, 非眩光处保持PBR着色结果
             float3 glowCol = vColor.rgb * 1.5;  // 眩光色: 基础色提亮50%
             col = lerp(col, glowCol, worFlow * 0.6);
             // 全局呼吸
             col *= (0.95 + 0.05 * sin(uTime * 3.0));
         }
         // 自定义颜色模式: pbrShadeMesh后再乘纹理亮度(翅脉/鳞片图案), ×2提亮
         // 炫彩蝶/小精灵(isv>=8)例外: 颜色由worley流光计算, 不能被customTexLum覆盖
         if(vAtlasColor == 0 && isv < 8) col *= customTexLum * 2.0;
         // 发光: 只对非闪蝶(默认)/非炫彩蝶/非小精灵在此统一处理 (它们已各自处理发光)
         // 自定义颜色模式的闪蝶(isv==0, vAtlasColor==0)走通用路径, 允许发光
         bool isSpecialGlow = (isv==8) || (isv==9) || (isv==0 && vAtlasColor != 0);
         if(vGlow > 0.01 && !isSpecialGlow){
             // 系数1.3 — g=0.2→1.26x起步可感知, g=1.5≈2.95x强发光
             // (乘法提亮保持色相)
             col *= (1.0 + vGlow * 1.3);
         }
         // === 炫彩蝶/小精灵光晕 (在shading之后) ===
         // 关键: 用乘法提亮保持色相, 绝不加法推向白色
         if(isv >= 8 && vGlow > 0.01){
             float gs = max(vGlow, 0.0);
             float spanAll = abs(vUV.y - 0.5) * 2.0;
             // 光晕色: 用户自定义颜色
             float3 haloC = (length(vColor.rgb) > 0.01) ? vColor.rgb : col;

             // 整体发光: 适度乘法提亮, 保持色相 (不推向白色/不偏青)
             col *= (1.0 + gs * 0.18);

             // 翅尖+外缘: 混合halo色 (mix保持饱和度, 不用加法)
             float eGlow = smoothstep(0.10, 1.0, wingU) * smoothstep(0.05, 1.0, spanAll);
             col = lerp(col, haloC * 1.4, eGlow * gs * 0.35);

             // 外缘描边: 混合halo色
             float rHalo = smoothstep(0.50, 1.0, spanAll) * smoothstep(0.05, 1.0, wingU);
             col = lerp(col, haloC * 1.5, rHalo * gs * 0.35);

             // 翅尖脉冲: 乘法调制
             float tip = smoothstep(0.4, 1.0, wingU) * (0.5 + 0.5 * sin(uTime * 3.0 + vSeed * 0.5));
             col *= (1.0 + tip * gs * 0.30);

             // 时间呼吸: 乘法脉动
             float pulse = 1.0 + 0.15 * sin(uTime * 2.0 + vSeed * 0.3);
             col *= pulse;

             // worley流光斑点: 非均匀发光 — GPU worley2D, 与主着色一致的动画速度
             // 仅炫彩蝶(isv==8): 小精灵(isv==9)已去除worley眩光
             if(isv == 8){
                 float2 cycW = worley2D(float2(wingU, vUV.y) * 5.0 + float2(uTime * 2.0, -uTime * 1.2), 1.0);
                  float cycGlow = 1.0 - smoothstep(0.02, 0.50, cycW.x);
                 col *= (0.85 + pow(cycGlow, 1.5) * gs * 0.50);
             }
         }
          if(vGlow > 0.01) col *= (0.85 + vBlink * 0.15);
          // isv>=8: 不做等比归一化 — worley眩光需要HDR值保留明暗差异
          // 归一化会把增亮的眩光斑点压回1.0, 抹掉明暗对比
          col = clamp(col, 0.0, 4.0);
          // 昼夜/天气光照 (#10077): 受光昆虫翅膀乘; 炫彩蝶/小精灵等发光体
          // 不乘 (风主: 自发光粒子亮度不随昼夜变暗)
          bool glowInsect = (isv >= 8) || (vGlow > 0.01);
          if(!glowInsect) col *= uWeatherLight;
          fragSet(float4(col*a, a));
         return;
      } else if(vType==5u){
       // 飞鸟非翅部件: 物种 albedo, 着色参数与凤蝶身体完全相同
       int bsv = clamp(vTexIdx - 52, 0, 9);
       float3 birdBody;
        if(bsv==0){ birdBody=float3(0.72,0.54,0.36); }
        else if(bsv==1){ birdBody=float3(0.32,0.38,0.55); }
        else if(bsv==2){ birdBody=float3(0.58,0.42,0.26); }
        else if(bsv==3){ birdBody=float3(0.80,0.80,0.78); }  // 雁: 浅灰白(照图)
        else if(bsv==4){ birdBody=float3(0.90,0.90,0.88); }
        else if(bsv==5){ birdBody=float3(0.55,0.54,0.58); }  // 鸽: 灰蓝(照图)
        else if(bsv==6){ birdBody=float3(0.74,0.56,0.38); }
        else if(bsv==7){ birdBody=float3(0.80,0.80,0.78); }  // 雁阵
        else if(bsv==8){ birdBody=float3(0.90,0.91,0.93); }
        else { birdBody=float3(0.90,0.52,0.52); }            // 火烈鸟: 粉加深(照图)
       float bodyA = vColor.a * endFade * atmosW;
       if(bodyA < 0.005) discard;
       float3 col = birdBody;
       float2 shadeUV = float2(vUV.y, 0.5);
       if(utag < 3.0){
        float tu = clamp((utag - 2.05) / 0.9, 0.0, 1.0);
        float tv = vUV.y;
        if(bsv == 1){
            float notch = smoothstep(0.15, 0.75, tv) * (1.0 - smoothstep(0.0, 0.35, abs(tu - 0.5) * 2.0));
            if(notch > 0.45) discard;
            bodyA *= (1.0 - notch * 0.6);
        }
        float nTail = (bsv==2) ? 7.0 : (bsv==4) ? 6.0 : 5.0;
        float stripe = abs(frac(tu * nTail + 0.5) - 0.5) * 2.0;
        float shaft  = 1.0 - smoothstep(0.0, 0.22, stripe);
        float endDark = smoothstep(0.72, 1.0, tv);
        if(vAtlasColor != 0){
         col = lerp(col, col*1.25, shaft*0.5);
         col *= (0.90 + 0.10 * smoothstep(0.0, 0.15, tv));
           if(bsv==1) col = lerp(col, float3(0.10,0.10,0.16), endDark*0.9);
           else if(bsv==4) col = lerp(col, float3(0.84,0.84,0.85), endDark*0.45); // 白鹤尾白(照图)
           else if(bsv==3||bsv==7) col = float3(0.30,0.26,0.22);  // 雁: 深褐尾(照图)
           else if(bsv==5) col = float3(0.42,0.42,0.46);          // 鸽: 深灰尾(照图)
           else col = lerp(col, col*0.45, endDark*0.7);
        } else {
         col = vColor.rgb * (0.5 + shaft*0.2);
         col *= (1.0 - endDark*0.35);
        }
        shadeUV = float2(tu, tv);
       } else if(utag < 4.0){
        if(vAtlasColor != 0){
          if(utag >= 3.89){
           // 脚(3.9): 白鹤黑脚(照图), 火烈鸟粉, 鸥黄褐, 其余暗灰
           if(bsv==4)      col = float3(0.16,0.15,0.14);
           else if(bsv==9) col = float3(0.90,0.58,0.58);
           else if(bsv==8) col = float3(0.58,0.48,0.38);
           else            col = float3(0.25,0.22,0.18);
          } else if(utag >= 3.75){
           // 喙: 白鹤浅褐(照图)
           if(bsv==4)      col = float3(0.60,0.45,0.25);
           else if(bsv==9) col = float3(0.20,0.12,0.10);
           else if(bsv==8) col = float3(0.65,0.55,0.25);
           else if(bsv==2) col = float3(0.20,0.15,0.10);
           else            col = float3(0.25,0.18,0.10);
          } else if(utag >= 3.3){
           // 头: 白鹤头黑连黑颈, 额/眼周红斑(照图, v 0.40-0.54=喙侧前额)
           if(bsv==4){
            col = float3(0.13,0.12,0.12);
            float rp = smoothstep(0.38,0.44,vUV.y) * (1.0 - smoothstep(0.50,0.58,vUV.y));
            col = lerp(col, float3(0.82,0.28,0.14), rp);
           }
           else if(bsv==1) col = float3(0.10,0.10,0.16);
           else if(bsv==2) col = float3(0.44,0.38,0.30);
           else if(bsv==8) col = float3(0.88,0.89,0.90);
          } else {
          if(bsv==4) col = float3(0.15,0.15,0.16);
          else if(bsv==1) col = float3(0.12,0.12,0.18);
          else if(bsv==5){
           float irid = sin(vUV.y * 14.0 + vSeed * 6.28) * 0.5 + 0.5;
           col = lerp(float3(0.16,0.38,0.22), float3(0.38,0.16,0.38), irid);
          }
         }
        } else {
         col = vColor.rgb * 0.8;
         if(utag >= 3.75) col = vColor.rgb * 0.35;
        }
       } else {
        float bodyPos = clamp(vUV.y, 0.0, 1.0);
        shadeUV = float2(bodyPos, vUV.y);
        if(vAtlasColor != 0){
         float belly = smoothstep(0.30, 0.90, bodyPos);
         if(bsv==4||bsv==8)   col = lerp(col, float3(0.90,0.90,0.88), belly*0.5);
         else if(bsv==0||bsv==6) col = lerp(col, float3(0.72,0.60,0.45), belly*0.4);
         else if(bsv==3||bsv==7) col = lerp(col, float3(0.60,0.55,0.45), belly*0.4);
         else if(bsv==9)      col = lerp(col, float3(0.98,0.72,0.75), belly*0.5);
         float furN = uPerlinNormalTex.Sample(s0, float2(bodyPos*6.0 + vSeed*0.7, vSeed*0.3)).r;
         col *= (0.85 + furN*0.25);
        } else {
         col = vColor.rgb * 0.5;
        }
       }
        // 与凤蝶身体同一行 pbrShadeMesh 参数 (isv==1 蝴蝶身体)
        col = pbrShadeMesh(col, shadeUV, vSeed, 35.0, 0.8, 0.45, 0.0, 0.2);
        if(vAtlasColor == 0 && utag >= 4.0) col += vColor.rgb * vRim * 0.3;
        col *= uWeatherLight; // 鸟身×昼夜/天气光照 (#10077 出口统一)
        fragSet(float4(col*bodyA, bodyA));
       return;
      } else if(utag >= 5.0) {
       // === 身体: 程序化着色 (深色+体节+毛绒+头胸腹区分+高光) ===
        float bodyPos = clamp(utag - 5.0, 0.0, 1.0); // 0=头部, 0.5=胸部, 1=尾端
       float bodyA = vColor.a * endFade * atmosW;
       if(bodyA < 0.005) discard;
       float3 bodyCol;
       float bodyGirth = abs(vUV.y - 0.5) * 2.0;
       float bodyMid = 1.0 - bodyGirth;
       // 毛绒noise: 用预生成纹理替代2次perlin3D
       float2 furUV1 = float2(bodyPos * 4.0 + vSeed * 0.7, vUV.y * 4.0 + vSeed * 0.3);
       float2 furUV2 = float2(bodyPos * 6.0 + vSeed * 1.3, vUV.y * 6.0 + vSeed * 0.5);
       float furN1 = uPerlinNormalTex.Sample(s0, furUV1).r;
       float furN2 = uPerlinNormalTex.Sample(s0, furUV2).r;
       // 胸部高光带 (显示体积感)
       float thoraxHi = smoothstep(0.15, 0.35, bodyPos) * (1.0 - smoothstep(0.35, 0.55, bodyPos));
       if(vAtlasColor != 0){
        bool isBee=(isv==4),isBeetle=(isv==5),isDragon=(isv==6),isDamsel=(isv==7),isFantasy=(isv>=8);
        if(isBee){
         // 蜜蜂: 黄黑条纹 (增亮)
         if(bodyPos<0.12) bodyCol=float3(0.35,0.25,0.15);
         else if(bodyPos<0.38){
          bodyCol=float3(0.92,0.70,0.12);
          bodyCol = lerp(bodyCol, float3(1.0,0.85,0.25), furN1*0.4);
         } else {
          float stripe=frac(bodyPos*11.0);
          if(stripe>0.5) bodyCol=float3(0.92,0.68,0.10);
          else bodyCol=float3(0.15,0.10,0.05);
         }
         } else if(isBeetle){
          // 甲虫: 金属虹彩 (不用bodyMid避免棱面)
          float bh=155.0+bodyPos*45.0;
          bodyCol=fshsl(bh/360.0,0.55,0.50);
          bodyCol+=float3(0.15,0.20,0.10)*furN1;
          bodyCol*=0.75+furN2*0.20;
         } else if(isDragon||isDamsel){
          // 蜻蜓/豆娘: 金属色+条纹 (变深V=0.35)
          float segStripe=frac(bodyPos*16.0);
          float bh=isDragon?(155.0+bodyPos*40.0):(195.0+bodyPos*30.0);
          bodyCol=fshsl(bh/360.0,0.65,0.35);
          if(segStripe>0.7) bodyCol*=0.30;
          bodyCol*=0.80+furN1*0.15;
         } else if(isFantasy){
          // 炫彩蝶(isv8)紫色C834F5(hue≈286), 小精灵(isv9)黄色FFDF07(hue≈52)
          // 身体色相跟随各自翅膀初始颜色, 保持整体一致
          if(isv == 9){
           float hue=52.0+bodyPos*14.0+sin(uTime*3.0+vSeed*0.1)*6.0;
           bodyCol=fshsl(hue/360.0,0.85,0.50);
           bodyCol+=float3(0.20,0.16,0.02)*vGlow;
          } else {
           float hue=280.0+bodyPos*60.0+sin(uTime*3.0+vSeed*0.1)*20.0;
           bodyCol=fshsl(hue/360.0,0.60,0.55);
           bodyCol+=float3(0.15,0.10,0.20)*vGlow;
          }
            } else {
              // 蝴蝶身体: 深棕色 (更暗更细, 减少视觉干扰)
              bodyCol = float3(0.10, 0.07, 0.05);
              float seg = frac(bodyPos * 18.0);
              if(seg > 0.85) bodyCol = float3(0.13, 0.09, 0.06);
              float furMask = furN1*0.6 + furN2*0.4;
              bodyCol = lerp(bodyCol, float3(0.16, 0.12, 0.08), furMask*0.20);
            }
            // PBR per-pixel BRDF统一应用于所有贴图颜色物种
            bodyCol = pbrShadeMesh(bodyCol, float2(bodyPos, vUV.y), vSeed, 35.0, 0.8, 0.45, 0.0, 0.2);
            if(vGlow>0.01) bodyCol += float3(0.1,0.06,0.15) * vGlow * 1.5;
          } else {
           // 自定义颜色模式
           bodyCol = pbrShadeMesh(vColor.rgb * 0.5, float2(bodyPos, vUV.y), vSeed, 35.0, 0.8, 0.50, 0.0, 0.15);
           float seg=frac(bodyPos*14.0);
           if(seg>0.8) bodyCol*=0.65;
           bodyCol += vColor.rgb * vRim * 0.3;
           if(vGlow>0.01) bodyCol += vColor.rgb * vGlow * 0.5;
          }
          // 昼夜/天气光照 (#10077): 受光昆虫身体乘; 发光种类(炫彩蝶/小精灵)豁免
          if(!(isv >= 8 || vGlow > 0.01)) bodyCol *= uWeatherLight;
          fragSet(float4(bodyCol*bodyA,bodyA));
        return;
      } else if(utag >= 4.0) {
       // === 复眼: 光泽球体 (增亮+强高光) ===
       float bodyA = vColor.a * endFade * atmosW;
       if(bodyA < 0.005) discard;
       float3 eyeCol;
       if(vAtlasColor != 0) {
        // 眼睛固定为黑色, 保留微弱高光
        eyeCol = float3(0.02, 0.02, 0.02);
        float eyeHi = pow(vRim, 0.4);
        eyeCol += float3(0.15, 0.15, 0.15) * eyeHi;
        eyeCol *= (0.8 + vLight * 0.20);
        } else {
         eyeCol = vColor.rgb * (0.7 + vLight * 0.35);
        }
        if(vGlow > 0.01) eyeCol += vColor.rgb * vGlow * 0.3;
        // 昼夜/天气光照 (#10077): 受光昆虫复眼乘; 发光种类整颗豁免(风主裁决)
        if(!(isv >= 8 || vGlow > 0.01)) eyeCol *= uWeatherLight;
        fragSet(float4(eyeCol * bodyA, bodyA));
       return;
      } else if(utag >= 2.55) {
       // === 腿 (增亮+分节高光) ===
       float bodyA = vColor.a * endFade * atmosW;
       if(bodyA < 0.005) discard;
       float3 legCol;
       if(vAtlasColor != 0) {
        bool isBee=(isv==4),isBeetle=(isv==5),isDragon=(isv==6),isDamsel=(isv==7),isFantasy=(isv>=8);
        if(isBee) legCol = float3(0.22, 0.16, 0.08);
        else if(isBeetle) {
         float bh = 150.0 + vUV.y*45.0;
         legCol = fshsl(bh/360.0, 0.35, 0.35);
         } else if(isDragon||isDamsel) legCol = float3(0.15, 0.13, 0.10);
         else if(isv == 9) legCol = fshsl(52.0/360.0, 0.80, 0.42); // 小精灵: 黄色FFDF07(腿)
         else if(isFantasy) {
          float hue = 280.0 + sin(uTime*3.0)*20.0;
          legCol = fshsl(hue/360.0, 0.5, 0.45);
         } else legCol = float3(0.15, 0.12, 0.08);
        float seg = frac(vUV.y * 8.0);
        if(seg > 0.7) legCol *= 0.6;
         legCol *= (0.8 + vLight * 0.25);
         // Rim光: 腿轮廓可见
         legCol += float3(0.15, 0.12, 0.10) * vRim;
        } else {
         legCol = vColor.rgb * (0.5 + vLight * 0.5);
        }
        if(!(isv >= 8 || vGlow > 0.01)) legCol *= uWeatherLight; // 腿×昼夜/天气(#10077; 发光种类豁免)
        fragSet(float4(legCol * bodyA, bodyA));
       return;
      } else {
       // === 触角 (增亮+末端球杆) ===
       float bodyA = vColor.a * endFade * atmosW;
       if(bodyA < 0.005) discard;
       float3 antCol;
       if(vAtlasColor != 0) {
        bool isBee=(isv==4),isBeetle=(isv==5),isDragon=(isv==6),isDamsel=(isv==7),isFantasy=(isv>=8);
         if(isBee) antCol = float3(0.20, 0.15, 0.08);
         else if(isBeetle) antCol = float3(0.15, 0.12, 0.06);
         else if(isDragon||isDamsel) antCol = float3(0.10, 0.09, 0.07);
         else if(isv == 9) antCol = fshsl(52.0/360.0, 0.80, 0.42); // 小精灵: 黄色FFDF07(触角)
         else if(isFantasy) {
          float hue = 280.0 + sin(uTime*3.0)*20.0;
          antCol = fshsl(hue/360.0, 0.5, 0.45);
         } else antCol = float3(0.12, 0.10, 0.07);
        // 末端球杆 (凤蝶特征: 触角末端膨大)
        float antTip = smoothstep(0.6, 1.0, vUV.y);
        antCol = lerp(antCol, float3(0.30,0.22,0.16), antTip * 0.6);
         antCol *= (0.75 + vLight * 0.30);
         // Rim光
         antCol += float3(0.12, 0.10, 0.08) * vRim;
        } else {
         antCol = vColor.rgb * (0.5 + vLight * 0.5);
        }
        if(!(isv >= 8 || vGlow > 0.01)) antCol *= uWeatherLight; // 触角×昼夜/天气(#10077; 发光种类豁免)
         fragSet(float4(antCol * bodyA, bodyA));
        return;
       }
   }

 float2 uv = vUV;  // 初始化为 mesh 原始 UV, 有 atlas 时重映射
 // 鱼群实体 mesh: 皮肤贴图+体形光影
  if(vType==6u){
     // ═══ 鱼群 FS ═══
     // 架构: 贴图承载全部颜色(标准图真值配色/鳃裂/嘴线/眼 全预生成进atlas)
     //       FS只做物理光照(pbrShadeMesh物种表) + fresnel湿滑 + 自定义色 + 水下变暗
     // 贴图布局: 身体v∈[0,0.85](0背缝→0.5侧腰→0.85腹缝) — 鳍/尾按解剖站
     //           采样同一身体带, 鳍与身体同一pixel shader同一贴图
     // 动态域槽(vTexIdx≥uDynTexBase, 如鱼缸36物种fbx)的原生贴图UV不适用
     // 内置锦鲤分区语义(utag 0尾/1背/2胸/4身体/koi体带v∈[0,0.85]) — 钳位
     // clamp(vTexIdx-62,0,9)把全部动态槽钉死71槽+按koi分区映射原生UV
     // =错槽错模错色(注入缺位时"黑鱼/种类错乱")。own-domain判定后: 槽=自身,
     // UV=原生直采(u=fract, v=1-fract行序, 与扩展注入严格同源); utag/isBodyU
     // 强制关闭(防原生U误落koi身体区触发背面剔除=随机剔面破损)。
    int fsv=clamp(vTexIdx-62,0,9);
    int fishSlot=62+fsv;
    bool dynFishF = (vTexIdx >= uDynTexBase);
    if(dynFishF){ fsv = 0; fishSlot = clamp(vTexIdx, 0, 511); }
    float ufrac=frac(vUV.x);
    float utag=floor(vUV.x+1e-3);       // 0尾 1背 2胸 3二背/臀/腹 4身体
    bool isBodyU = (!dynFishF && utag>3.5&&utag<4.5);
    // 鳍/尾与身体同一贴图带同一采样 — "鳍带A/B独立带+鳍特判
    // 光照/鳍条/透光/渐隐全套旁路"会使鳍尾与身体颜色亮度域割裂。
    // 鳍=身体皮肤延伸膜, u=tag+解剖站t(finMembrane
    // 重写编码), 按解剖站采样身体同款皮肤带 → 同一pixel shader同一贴图
    float uB=0.5, vB=0.5;                // 解剖站采样坐标(块外custom色/暗化/PBR共用)
    float2 faSz = float2(0.0,0.0);               // 提升作用域 — 折射块slot保护/色散/风浪换算共用
    float2 slotMinV = float2(0.0,0.0), slotMaxV = float2(1.0,1.0);  // slot安全采样带 (块外折射钳制用)
    if(fishSlot>=0&&fishSlot<uAtlasCount){
     float4 fa=uAtlasUVs[fishSlot];
     float vy=clamp(vUV.y,0.0,1.0);
     if(dynFishF){                       // 动态槽(fbx原生UV): 直采(注入缺位回退)
         uB=clamp(frac(vUV.x),0.004,0.996);
         vB=clamp(1.0-frac(vUV.y),0.004,0.996);
      } else if(isBodyU){                 // 身体: 整圈绕轴v∈[0,0.875](背0/右腰0.219/腹0.4375/左腰0.656/背0.875)
          uB=ufrac; vB=vy*(0.874/0.875);  // vB=0.875会双线性混入贴图鳍带白行(y112起w≥0.875), 收缩到末身体行0.874防白线
      } else if(utag<0.5){                // 尾: uB=弦向(尾柄0.87→尾端0.995), vB=轮廓站
          float ufracK=clamp(ufrac/0.98,0.0,1.0);       // 轮廓0顶叶→1底叶
          uB=lerp(0.87,0.995,vy);
           vB=(fsv==5||fsv==6||fsv==9) ? lerp(0.58,0.24,ufracK)    // 水平月牙尾=体侧延伸(左腰→右腰)
                                         : lerp(0.41,0.04,ufracK);  // 竖尾背缘0.41(近背中线)→腹缘0.04(腹带)
      } else if(utag<1.5){                // 背鳍+二背: 背中线带(背色连续)
          uB=ufrac; vB=0.40+0.08*vy;
      } else if(utag<2.5){                // 胸鳍: 体侧中带(右腰域0.17-0.33)
          uB=ufrac; vB=0.17+0.16*vy;
      } else {                            // 臀/腹: 腹侧带(腹缝域)
          uB=ufrac; vB=0.05+0.10*vy;
      }
     float2 uvi=float2(clamp(uB,0.004,0.996), clamp(vB,0.004,0.996));
     faSz = fa.zw - fa.xy;
     slotMinV = fa.xy + faSz*0.002;
     slotMaxV = fa.zw - faSz*0.002;
     uv = lerp(fa.xy + faSz*0.004, fa.zw - faSz*0.004, uvi);
    }
    // 水面鱼per-pixel折射 — ①纹理微扭(atlas uv随波梯度偏移, 图案扭动)
    // ②焦散聚光(Laplacian波峰聚焦亮带) — VS只留平滑轮廓弯扭(去per-vertex风噪
    // 后无混叠), 像素级细节折射在此完成: 平滑无撕裂且扭曲清晰可见
    // ③风生微波windRipple(ps_render
    //   1:1全频, pert×kImg2Atlas严格换算=背景像素级同源) — 平静sim时鱼扭动≠0,
    //   与背景波光粼粼同步; ④slot边界保护(防邻slot重影隐患); ⑤色散折射
    //   (R/B通道分离采样, 真折射色散特征); ⑥风浪波峰焦散亮带(波光扫过鱼身)
    float rwCaust = 0.0;
    float rwGate = clamp(vWindDrv, 0.0, 1.0);
    float2 twOff = float2(0.0,0.0);
    float crestW = 0.0;
    if(rwGate > 0.001 && uRippleE.z > 0.5){
        float2 sUV = gl_FragCoord.xy / max(uScreenSize, float2(1.0,1.0));
        float stF = 0.006;
        float2 clR = float2(0.003, 0.997);
        float hC0 = uRippleHF.Sample(s0, clamp(sUV, clR, clR)).r;
        float hX1 = uRippleHF.Sample(s0, clamp(sUV + float2(stF, 0.0), clR, clR)).r;
        float hX0 = uRippleHF.Sample(s0, clamp(sUV - float2(stF, 0.0), clR, clR)).r;
        float hY1 = uRippleHF.Sample(s0, clamp(sUV + float2(0.0, stF), clR, clR)).r;
        float hY0 = uRippleHF.Sample(s0, clamp(sUV - float2(0.0, stF), clR, clR)).r;
        float2 gradW = float2(hX1 - hX0, hY1 - hY0);      // sim域波梯度(平滑)
        float lapW = (hX1 + hX0 + hY1 + hY0) * 0.25 - hC0;
        // 图案微扭限幅 — 波前陡峭处gradW尖峰→偏移逼近slot宽时同区atlas
        // 重复采样=扇面弧形层叠重影; 比例压缩封顶平滑无撕裂
        twOff = gradW * 1.6 * rwGate;
        // 风生微波(全频) — 背景iuv2=iuv+off×pert, 鱼屏上扭动像素=off×pert×
        // 图片像素 ⇒ atlas uv扭动=off×pert×imgPx/slotPx (textureSize严格换算,
        // 与背景像素级同源: 风浪大时鱼与背景扭曲同比放大)
        // windRipple语义域=图片UV(+v=下, dx11ripples同源), sUV=GL屏幕UV
        // (+y=上) → 喂函数前y翻转, 输出offset.y再翻回 — 否则波纹方向上下
        // 镜像(与背景水波传播方向相反)
        if(uRippleC.z > 1e-4){
            float3 wr = windRippleVec(float2(sUV.x, 1.0 - sUV.y),
                                    float3(uRippleC.xy, uRippleC.z), uRippleD);
            uint awF, ahF, aeF;
            uTextureAtlas.GetDimensions(awF, ahF, aeF);   // GL: textureSize(uTextureAtlas,0).xy
            float2 atlasSz = float2(awF, ahF);
            float slotPx = max(faSz.x * atlasSz.x, 8.0);
            float imgPx = max(uImgRect.z, 1.0);
            twOff += float2(wr.x, -wr.y) * uRippleB.y * (imgPx / slotPx) * rwGate;
            crestW = wr.z;
        }
        float twLen = length(twOff);
        if(twLen > 0.018) twOff *= 0.018 / twLen;
        // 鳍区全幅微扭保留(折射扭曲需清晰可见; 测试图"层叠"为多条鱼叠加
        //  非微扭伪影)
        rwCaust = clamp(lapW * 34.0, 0.0, 1.0) * rwGate;  // sim波峰聚焦焦散
        // 风浪波峰亮带 — slope>0=波峰面, 随windPhase推进扫过鱼身(波光流动);
        // 幅度∝pert(与背景specular同受折射滑条控制), 满风0.87×0.03×18≈0.47可见亮纹
        rwCaust += max(crestW, 0.0) * uRippleB.y * 18.0 * rwGate;
        rwCaust = clamp(rwCaust, 0.0, 1.0);
    }
    // slot边界保护 — twOff后钳回slot内缩0.002带 (鱼边缘像素
    // 基础uv距slot边仅0.004, +0.018微扭必越界采邻slot=扇面弧形层叠重影;
    // 2%slot宽冻结带位于鳍尖轮廓2px内, 视觉无感)
    uv = clamp(uv + twOff, slotMinV, slotMaxV);
    // 色散折射 — 真折射介质色散: 红光偏折<蓝光 → 扭曲边缘R/B分离彩虹边
    // (扭动<0.002 atlas uv时不色散省采样; ±12%分离, 18px扭动时≈2px彩边)
    float4 tc;
    {
        // 分页atlas — 鱼槽页号(越界防护fishSlot<0时层0)
        float fishPg = (fishSlot>=0 && fishSlot<uAtlasCount)
                       ? (float)uAtlasPages[fishSlot] : 0.0;
        float twLenD = length(twOff);
        if(twLenD > 0.002 && vAtlasColor != 0 && rwGate > 0.001){
            float2 uvR = clamp(uv - twOff * 0.12, slotMinV, slotMaxV);
            float2 uvBc = clamp(uv + twOff * 0.12, slotMinV, slotMaxV);
            float4 tcA = uTextureAtlas.Sample(s0, float3(uv, fishPg));
            tc = float4(uTextureAtlas.Sample(s0, float3(uvR, fishPg)).r, tcA.g,
                      uTextureAtlas.Sample(s0, float3(uvBc, fishPg)).b, tcA.a);
        } else {
            tc = uTextureAtlas.Sample(s0, float3(uv, fishPg));
        }
    }
    // 鱼缸: Lua注入钩子 — 皮肤直采覆盖入口(非分区UV的fbx原始皮肤
    // 贴图变体)。注入代码可覆盖tc(含twOff折射偏移重采样)/discard软件背面
    // 剔除(isBodyU对原始UV恒false=内置身体剔除不生效, 需注入自理)。
    // 作用域: tc/uv/twOff/slotMinV/slotMaxV/rwGate/rwCaust/uwDark/uwTint/
    // vUV/vType/vTexIdx/vAtlasColor/vSeed/vNormalTrueVS/uAtlasUVs/uTextureAtlas。
    // uwDark/uwTint 声明前移到钩子之前(纯读取) — 注入代码会引用两者,
    // 声明在钩子之后会致注入代码编译失败(mesh程序整体编译失败)。
    float uwDark = clamp(vWindDrv, 0.0, 1.0);
    float3 uwTint = lerp(float3(1.0,1.0,1.0), float3(0.22,0.34,0.46), uwDark);
    // @LUA_INJECT:fs_fish_skin
    // 身体区软件背面剔除(按片元真实视线向量判定, 与鱼缸fish.lua同构):
    // 鱼偏离屏心(内置相机C=2H广角)时真实视线含显著
    // xy分量, 恒定视轴(0,0,1)把正对相机的flank(法线z=−sinε<−0.02)误判背面整片
    // 剔除。T=片元→相机=(−wx,−wy,viewZ)(相机位于(0,0,cameraDist)); 屏心处
    // T≡(0,0,1)与恒定视轴语义一致。
    // (阈值放宽会致头端背面扇区透出成尖刺伪影, 极点区法线混杂必须严剔除;
    //  尾根白点=极点扇背景透出, 待极点几何错位方案另修)
    float3 toCamFish = normalize(float3(-vLocalPos.xy, vLocalPos.z));
    // 深背面剔除=零颜色+保留深度写入, 阈值-0.75(与鱼缸统一):
    // ①discard连深度丢→深度洞→垂直屏幕+弯曲时对面段内面暴露(穿模), 改
    // 零色写深(premultiplied src=0不变色)自遮挡完整; ②浅背面(-0.75~0)不剔
    // —法线残差(插值/变形修正二阶项)在临界带的误剔面写深反挡可见面
    // =特定角度穿模, 深度测试兜底浅背面, 薄片/弯曲flank/胸鳍
    // 摆动面(±0.6~0.7)永不误剔, 仅深背面(端面/远侧壁<-0.75)保留过度绘制优化
    if(isBodyU && dot(normalize(vNormalTrueVS), toCamFish) < -0.75){
        fragSet(float4(0.0,0.0,0.0,0.0));
        return;
    }
    // 不做鳍膜双面受光旁路补偿 — 光照全部在pbrShadeMesh内vNormalVS双面
    // 翻转完成; 鳍特判分支会使鳍尾与身体显示效果不一致, 统一走身体同一光照路径
    float3 body=tc.rgb;
    // 解剖站(背中线居中布局): el=cos(2π·vB/0.875) ∈[-1背中线,+1腹缝],
    // vb=(1+el)/2 与仰角vb(0背0.5侧1腹)同语义(vB0.4375背中线→vb0) —
    // 身体/鳍/尾带采样统一, 腹缝两侧连续, 左右flank各占vB半幅=贴图异纹
    float vb=(1.0+cos(vB/0.875*6.28318))*0.5;
    float koiBlobMask = 0.0;             // 绯盘掩码: 环境光保底对红斑豁免(贴图+自定义色两模式共用)
    float koiInkMask = 0.0;              // 墨斑掩码(#2072) — 环境光保底全豁免(保纯黑, 见fsv2块)
    float koiEyeMask = 1.0;              // 眼盘掩码 — 环境光保底豁免(防纯黑眼被提亮成灰团)
    // 3D眼盘(全鱼种共用mesh眼凸点): 模型绑定空间(未缩放)球面距离场 —
    // 眼点=mesh眼凸点(±0.02654,-0.01281,-0.17511), 半径0.0055
    // 免疫头部UV极点畸变("眼碎片")且各物种kFishScale缩放零影响(未缩放空间)
    float bestEye = 9.0;
    bool finFragF = (vFishFin > 0.45) || (utag < 3.5);   // 鳍/尾段(眼绘制排除, 块外全局)
    if(isBodyU && !finFragF){
        float3 eC0 = float3((vMeshPos.x >= 0.0 ? 1.0 : -1.0)*0.02654, -0.01281, -0.17511);
        bestEye = distance(vMeshPos, eC0) / 0.0055;   // 眼半径相对0.0055归一
        koiEyeMask = smoothstep(0.90, 1.50, bestEye);
    }
    // 红锦鲤(shader内worley+perlin整张贴图域白底红斑):
    // 噪声域=圆柱面3D (cosθ,sinθ,uB·kz) — 跨背/腹缝连续, 左右flank采样点
    // 不同=天然不对称, 每条鱼seed偏移域各不相同; F1距离场+perlin边界扰动=
    // 边缘圆润有机大斑块; 背侧权重(el)/头区加密/头前恒红(禁头白)/尾段稀疏
    // (禁头白尾红)/鳍尾纯白; 约10%全身红(鳍也红). 自定义色模式下斑染用户色.
    if(fsv==2){
        uint h = (uint)(vSeed * 1048576.0);
        h ^= h >> 16; h *= 2246822519u; h ^= h >> 13;
        h *= 3266489917u; h ^= h >> 16;
        float blobK = 0.0;
        bool koiFull = (h & 255u) < 26u;   // 10%全身红
        bool finFrag = (vFishFin > 0.45) || (utag < 3.5);
        if(koiFull){
            blobK = 1.0;
        } else if(isBodyU && !finFrag){
            float thK = vB / 0.875 * 6.28318;
            float3 sOff = float3((float)(h & 255u), (float)((h>>8) & 255u),
                             (float)((h>>16) & 255u)) / 255.0 * 9.73;
            // 红斑=背扇区局部展开2D域worley:
            // thK∈[π±1.82]背带线性展开成sect∈[0,1], worley细胞
            // 只在背带内随机 → 红斑中心恒在正背; 带外(腹/侧下)backW=0必白。
            // 轴3.2格/体长, 带宽0.55格; 红盘直径由thQ控制且<细胞格距
            // (0.48+edge<0.5恒离散 — 提thQ会让相邻红盘越过Voronoi边界
            // 融合成链状长条)。
            // backW带缘陡降(0.70,0.90)=中心偏缘的红斑整体淡出而非
            // 半斑偏移(红斑视觉中心恒贴背中线)。
            // 缝在腹带外不跨缝; 左右flank带内坐标异值=天然不对称。
            float sect = (thK - 3.14159 + 1.949) / 3.898;
            float backW = 1.0 - smoothstep(0.70, 0.90, abs(sect - 0.5) * 2.0);
            float3 P = float3(uB * 3.2, sect * 0.55, 0.37) + sOff;
            float F1 = koiWorleyF1(P);
            float pb = perlin3D(P*2.0 + sOff.yzx*1.37);        // 边界有机扰动
            // ★#2072(风主#9366): 高频perlin阈值侵蚀±22% — 红盘边界不规则+
            // 局部碎化(幅度介于旧红斑0%与墨斑±45%之间, 频率4.3=7.3%体长波长,
            // 介于旧红15.6%与墨3.6%之间); E[红斑面积占比]不变(0.2047≈0.2041
            // 仿真实测, 墨斑覆盖率锚点稳定)
            float pb3r = perlin3D(P * 4.3 + sOff.zxy * 2.11);
            float dW = F1 + pb * 0.08;
            float elB = -cos(thK);             // 背中线布局: vB0.4375=背→cos=-1, 取负后+1=背
            // 阈值: thQ0.48(0.48+edge<0.5恒离散)×背中加权(0.75下限)×侵蚀调制。
            float thQ = (0.48 - 0.02*smoothstep(0.70, 0.96, uB))
                        * (0.75 + 0.25*smoothstep(-0.10, 0.75, elB)) * backW;
            thQ *= 1.0 + 0.22 * pb3r;
            float edge = 0.0086 + 0.0049*abs(pb);              // 细胞壁厚(窄=边界锐)
            blobK = 1.0 - smoothstep(thQ - edge, thQ + edge, dW);
            // 不做头斑 — 红斑全由worley场+保底斑(禁全白)承担。
        }
        // 眼豁免(3D球): 红斑不盖眼盘
        blobK *= smoothstep(1.05, 1.28, bestEye);
        // 背中段保底斑(禁全白): 每鱼背侧固定一块红斑(位置随seed偏移)
        // — worley随机下偶发全白鱼的兜底; 并入blobK后与红斑同链
        if(isBodyU && !finFrag){
            float bOff = (float)((h >> 5) & 31u) / 31.0 - 0.5;
            float bOff2 = (float)((h >> 11) & 31u) / 31.0 - 0.5;
            // 保底斑块径0.16/0.12与大红斑协调(防相对过小失去兜底观感)
            float duP = (uB - (0.30 + bOff*0.20)) / 0.16;
            float dvP = (vB - (0.40 + bOff2*0.06)) / 0.12;
            float midP = 1.0 - smoothstep(0.80, 1.02, length(float2(duP, dvP)));
            blobK = max(blobK, midP * 0.95);
        }
        koiBlobMask = blobK;
        // 绯盘无条件画纯红: 贴图模式=红锦鲤; 自定义色模式经下方hue旋转=
        // 斑精确变用户色相(只改变红斑的红色部分), 白底低饱和免疫
        body = lerp(body, float3(1.0, 0.0, 0.0), blobK);
        // ★#2072(风主#9356~#9362~#9364~#9384): 墨斑 — 20%鱼叠加纯黑斑, 总面积=
        // 红斑面积10~50%(每鱼随机inkC, 按红斑面积占比0.204标定), 墨斑独立
        // 分布于鱼体(白底/红斑上任意处, 不限制在红斑内=风主#9362)。
        // ★#9384: 全身红(koiFull)禁墨 — 全红鱼不出现黑斑, 墨仅红白个体。
        // perlin双频(风主#9364): 低频pb2扰动斑块位置+边界, 高频pb3调制阈值
        // ±45% → 边界不规则+侵蚀碎化(细碎)。独立worley域(sOff2+31.7与红斑
        // 场解耦, 频率x2=轴6.4格/体长, z=0.74远离红斑0.37平面)。
        // h2/h3=二次/三次murmur散列 — 门限位/覆盖率位/域偏移位与红斑h各
        // 字段解耦(乘法散列低bit相关, 单次散列复用h字节会偏置墨鱼斑纹相位)。
        // 阈值按数值仿真标定(temp/ink_calib7.py精确移植本块数学)。
        uint h2 = h * 2654435761u;
        h2 ^= h2 >> 16; h2 *= 2246822519u; h2 ^= h2 >> 13;
        h2 *= 3266489917u; h2 ^= h2 >> 16;
        if((h2 & 255u) < 51u && !koiFull && isBodyU && !finFrag){
            // 51/256≈20%有墨; 全身红禁墨(#9384); 身体域(鳍白)
            float inkC = 0.10 + 0.40 * (float)((h2 >> 8) & 255u) / 255.0;
            uint h3 = h2 * 2654435761u;
            h3 ^= h3 >> 16; h3 *= 2246822519u; h3 ^= h3 >> 13;
            h3 *= 3266489917u; h3 ^= h3 >> 16;
            float3 sOff2 = float3((float)(h3 & 255u), (float)((h3 >> 8) & 255u),
                              (float)((h3 >> 16) & 255u)) / 255.0 * 9.73 + 31.7;
            float thK2 = vB / 0.875 * 6.28318;
            float sect2 = (thK2 - 3.14159 + 1.949) / 3.898;
            float3 P2 = float3(uB * 6.4, sect2 * 1.1, 0.74) + sOff2;
            float pb2 = perlin3D(P2 * 2.0 + sOff2.yzx * 1.37);  // 低频: 斑块位置/边界有机扰动
            float pb3 = perlin3D(P2 * 4.3 + sOff2.zxy * 2.11);  // 高频: 阈值侵蚀→不规则+碎化
            float dW2 = koiWorleyF1(P2) + pb2 * 0.10;
            float edge2 = 0.0086 + 0.0049 * abs(pb2);
            // 红斑同构权重(背扇区带/背中加权/尾段收缩)×kB — 墨聚背带域,
            // 与红斑分布同构(昭和三色墨盘区), E[墨面积]=inkC×红斑面积占比
            float elB2 = -cos(thK2);
            float backW2 = 1.0 - smoothstep(0.70, 0.90, abs(sect2 - 0.5) * 2.0);
            float thQ2 = (0.48 - 0.02 * smoothstep(0.70, 0.96, uB))
                       * (0.75 + 0.25 * smoothstep(-0.10, 0.75, elB2)) * backW2;
            float thB = (0.35 + inkC * (1.56 - 1.12 * inkC)) * thQ2;
            thB *= 1.0 + 0.45 * pb3;   // ±45%局部阈值侵蚀 — 边界不规则+斑块碎化
            // 纯黑(与纯黑眼球同色0.020): hue旋转s≈0免疫(自定义色模式墨保黑),
            // PBR下黑反照率仅余湿高光; 独立斑→眼豁免显式(不再继承blobK)
            koiInkMask = (1.0 - smoothstep(thB - edge2, thB + edge2, dW2))
                       * smoothstep(1.05, 1.28, bestEye);
            body = lerp(body, float3(0.020, 0.020, 0.025), koiInkMask);
        }
    }
    // 鱼缸动态槽段豁免本内置分支(自定义颜色只改贴图色相) —
    // 鱼缸扩展在fs_fish_skin注入内自理hue旋转贴图采样(昆虫fs_paper_color
    // rgb2hsv同构), 本分支的vColor.rgb×亮度平色调制会把贴图结构压成单色=
    // 顶点色观感。
    // extFishDom=通用own-domain判定(vType==6u行为域 && vTexIdx≥
    // uDynTexBase动态域, 与registry/VS own-domain协议严格同源): 扩展自有
    // 槽段接管着色(零硬编码ID, 任意数量动态鱼类型通用); 内置鱼群62-71槽
    // 不受影响(>=uDynTexBase恒假)保持绯盘/内置自定义色原生路径。
    bool extFishDom = (vType == 6u && vTexIdx >= uDynTexBase);
    if(vAtlasColor == 0 && !extFishDom){
        // 自定义色=fs_fish_skin注入同构hue旋转(只改贴图色相):
        // 饱和度/明度全保留(皮肤纹理/暗线结构不丢; vColor×亮度tint对白底
        // 贴图会过曝+低sat淡色=纯白/失效观感), 白底低饱和像素hsv语义
        // 自动免疫(白肚保白); 红锦鲤绯盘(纯红高饱和)旋转=精确用户色。
        float3 cU = max(vColor.rgb, float3(0.0,0.0,0.0));
        float mxU = max(cU.r, max(cU.g, cU.b));
        float mnU = min(cU.r, min(cU.g, cU.b));
        if(mxU - mnU > 1e-4 && mxU > 1e-4){
            // 只改变色相 — 红锦鲤仅红斑红色部分变色, 白底
            // 低饱和像素hsv语义自动免疫(白肚保白), 饱和度/明度全保留
            float3 hsvU = rgb2hsv(body);
            hsvU.x = rgb2hsv(cU).x;                        // 用户色相精确替换
            hsvU.y = clamp(hsvU.y * 1.12, 0.0, 1.0);       // 微增饱和补偿旋转损耗
            body = hsv2rgb(hsvU);
        }
    }
    // 皮肤微纹理(幅度0.955-1.045 防塑料感)
    // 不做鳍条放射纹/鳍膜透光地板等程序化旁路 — 与身体纹理叠加会割裂;
    // 鳍采样身体带皮肤后明暗与身体完全同源; 微纹理坐标同步uB/vB连续。
    // micro纹理身体420/260频率为全uv设计, 鳍区uB域窄(背鳍仅0.13宽)重复少
    // =大块斑驳脏污感; 鳍区坐标×3.3细化=均匀细颗粒(灰噪质感保留, 斑块消除)
    float2 mUVs = isBodyU ? float2(uB*420.0, vB*260.0) : float2(uB*1400.0, vB*860.0);
    float micro = frac(sin(dot(floor(mUVs), float2(12.9898,78.233)))*43758.5453);
    body *= 0.955 + 0.09*micro;
    // 腹缘暗化(白腹在浅背景不可见=剪影幻觉) — 按
    // vb解剖站(身体/臀鳍/腹鳍/尾下叶腹侧统一暗化, 鳍与身体form-shadow连续)
    body *= 1.0 - 0.18 * smoothstep(0.80, 1.0, vb);
    // 水下暗化(水面范围鱼渲染在水波下方)走albedo染色路径 —
    // 乘在PBR输出之后会把光照结果一并压缩, 光照强度滑条响应被压到约减半;
    // 基底先染色, NdotL/specular在染色基底上全额响应 → 滑条灵敏度正常,
    // 观感仍是水下青蓝暗。
    body *= uwTint;
    // PBR光照: 物种统一湿皮肤(rough0.30/spec0.18 全鱼类同量级湿亮)
    // normalFreq取30(参照昆虫翅脉密度35-55, 全uv域30 tile) — 值0会使
    // tileScale=0 → perlinUV=常数(全表面同一法线扰动=法线贴图视效为零);
    // normalStrength由UI滑条per-emitter覆盖, 调用方传0不影响。
    // extFishDom(鱼缸动态槽段)在自定义色模式(vAtlasColor==0,
    // 合法用户色相经VS商品同源hsl2rgb路径)同样保持湿鱼鳞PBR —
    // 否则自定义色下落入通用(rough0.66/spec0.06)=干塑料鱼观感。
    if(vAtlasColor != 0 || extFishDom){
     float fishRough = 0.22f;                 // 全鱼珠光鳞片增强
     float fishSpec  = 0.32f;
     float fishMetal = 0.0f;
     if(fsv == 3){
      // 金锦鲤(fsv3)黄金金属质感: metallic 0.30(高金属=漫反射被吃光只剩暗金;
      // 0.30保留金色漫反射)+rough0.16宽叶高光面
      // +spec1.30强金光 — 金光增艳/提亮在PBR后加(见下方fsv3块)
      fishRough = 0.16f;
      fishSpec  = 1.30f;
      fishMetal = 0.30f;
     }
     if(vb < 0.28f) fishSpec *= smoothstep(0.04f, 0.28f, vb);
     body = pbrShadeMesh(body, float2(uB, vB), vSeed, 30.0, 1.0, fishRough, fishMetal, fishSpec);
     if(fsv == 3){
      // 金光增艳(乘性, 不破坏光照系数0全黑): 金黄饱和提升 — 背部(金)更浓,
      // 腹部(白)受抑制避免污染(腹白加权)
      float goldW = 1.0 - 0.55*smoothstep(0.62, 0.92, vb);
      body *= lerp(float3(1.0,1.0,1.0), float3(1.26, 1.10, 0.80), goldW);
     }
    } else {
     body = pbrShadeMesh(body, float2(uB, vB), vSeed, 30.0, 1.0, 0.66, 0.0, 0.06);
    }
    // 环境光保底(防暗部箭头马赛克) — 乘lightGate
    // (光照和环境光系数都=0必须全黑! 硬编码恒定亮度与光照参数无关;
    // pbrShadeMesh内部ambientColor已乘ambCoef双保险)
    float lightGate = clamp(clamp(vEmLight.z, 0.0, 1.0) + clamp(vEmLight.w, 0.0, 1.0), 0.0, 1.0);
    float lumF = dot(body, float3(0.333,0.333,0.333));
    // 阴影区提升0.38/1.4(防下方flank阴影带融黑背景=胸鳍脱离感;
    // 深色底提升过弱时阴影带被吞进背景)
    // 提升项按tc.rgb(白底物种=纯白)平推阴影区 — 深绯盘PBR后低亮度
    // 会被白光洗成粉; 绯盘掩码豁免85%提升(保阴影带轮廓提升语义,
    // 斑块保深绯饱和度); 墨斑(#2072)全豁免 — 纯黑被白光平推洗灰
    body += tc.rgb * uwTint * max(0.0f, 0.38f - lumF) * 1.4f * lightGate
          * (1.0f - 0.85f * koiBlobMask) * koiEyeMask * (1.0f - koiInkMask);
    // 菲涅尔湿滑边缘光(水生动物湿皮肤) — 同受lightGate门控
    // (尾柄/鳍根掠射暗侧融合"细尾柄"观感改善, 湿皮肤反光)
    float fres = pow(1.0 - clamp(vRim, 0.0, 1.0), 3.0);
    body += uwTint * float3(0.16,0.20,0.26) * fres * 0.30 * lightGate;
    body += uwTint * float3(0.10,0.13,0.17) * fres * 0.35 * lightGate;
    // 水下加色+焦散(暗化已前移albedo, 此处只做加色/焦散聚光)
    if(uwDark>0.001){
     body+=float3(0.02,0.05,0.07)*uwDark;
     // 焦散聚光亮带(水下视觉核心特征, 随波流动)
     if(rwCaust > 0.0){
      body *= 1.0 + rwCaust * 1.1;
      body += float3(0.10,0.14,0.18) * rwCaust * 0.6;
     }
    }
    // 3D眼盘矢量绘制(全鱼种; PBR/水下暗化之后=最终色层): 暗眶+纯黑眼球
    // +左上前方高光 — 免疫头部UV畸变与光照压暗
    if(isBodyU && !finFragF && bestEye < 1.32){
        float3 eC = float3((vMeshPos.x >= 0.0 ? 1.0 : -1.0)*0.02654, -0.01281, -0.17511);
        float sockM = (1.0 - smoothstep(0.94, 1.32, bestEye)) * smoothstep(0.80, 0.94, bestEye);
        body *= 1.0 - sockM * 0.22;                               // 暗眶
        float eyeBall = 1.0 - smoothstep(0.86, 0.96, bestEye);
        body = lerp(body, float3(0.020, 0.020, 0.025), eyeBall);     // 纯黑眼球
        float3 hlP = eC + float3((vMeshPos.x >= 0.0 ? 1.0 : -1.0)*(-0.0016), 0.0020, -0.0016);
        float hlM = 1.0 - smoothstep(0.18, 0.58, distance(vMeshPos, hlP)/0.0055);
        body = lerp(body, float3(0.95, 0.95, 0.96), hlM);            // 高亮高光(不可压暗)
    }
    // 不做鳍尖渐隐/鳍区alpha旁路 — 身体/鳍/尾统一alpha路径(同一pixel shader)
    float a=tc.a*vColor.a*endFade*atmosW;
    body *= uWeatherLight; // 鱼×昼夜/天气光照 (#10077 出口统一 — PBR/保底/
                           // 菲涅尔/焦散/眼盘全量, 夜里整体随场景变暗)
    if(a<0.005)discard;
    if(vGlow>0.01){ body+=tc.rgb*vGlow*0.35*(0.75+0.25*sin(uTime*3.0+vSeed*6.28)); }
    // 群鱼半透明暂停 — 半透明pass二次绘制同深度=z-fighting竖条纹
    // if(fsv>=5) a*=0.86;
    fragSet(float4(body*a,a));
    return;
   }
   // 雪雹实体 mesh: 雪flake×4 / 冰雹×2 / 陨石×4 (各变体贴图槽位82+hv)
   if(vType==8u){
    int hv=clamp(vTexIdx-82,0,9);
   int boltSlot=82+hv;
  if(boltSlot>=0&&boltSlot<uAtlasCount){
   float4 ba=uAtlasUVs[boltSlot];
    float2 uvi=clamp(vUV,(hv<=3)?0.0015:0.04,(hv<=3)?0.9985:0.96); // flake贴图满幅采样(六芒星臂贴边)
   uv=lerp(ba.xy,ba.zw,uvi);
  }
   float boltPg = (boltSlot>=0 && boltSlot<uAtlasCount) ? (float)uAtlasPages[boltSlot] : 0.0;
  float4 tc=uTextureAtlas.Sample(s0, float3(uv, boltPg));
  float clarity=clamp(uTypeVfx[8].x,0.0,1.5);
  float facet=clamp(uTypeVfx[8].y,0.0,1.5);
  float irreg=clamp(uTypeVfx[8].z,0.0,1.5);
  float emitGain=clamp(uTypeVfx[8].w,0.0,1.5);   // vfxD自发光强度(面板四级滑条)
  // flake/陨石分支的vfxA/B消费系数 (相对默认1.15/1.10归一, 默认=1.0保持R3观感)
  float flakeA_adj=clamp(uTypeVfx[8].x/1.15,0.55,1.35);
  float flakeF_adj=clamp(uTypeVfx[8].y/1.10,0.0,1.8);
  float metR_adj=clamp(uTypeVfx[8].x/1.15,0.5,1.5);
  float metF_adj=clamp(uTypeVfx[8].y/1.10,0.0,1.8);
  float NdV=clamp(vRim,0.0,1.0);
  float NdL=clamp(vLight,0.0,1.0);
  float3 col;
  float a;
    if(hv<=3){
     // === 雪flake billboard: 六芒星贴图直采 (alpha=形状, RGB=冰晶) ===
     // 贴图slots82-85程序化六芒星(透明底), VS quad四角UV[0,1]²直采; 恒面向相机
     // 增益≤0.85保留facet层次(增益>1会把贴图六分区/棱线明暗全截断255,
     // 枝晶内部=实心白块); 枝缘AA带冰棱透光; 镜面弱化
      float lit=lerp(0.55, 0.92, NdL);
      col=tc.rgb*(0.50+0.34*lit);
      float edgeGlow = smoothstep(0.18, 0.68, tc.a) * (1.0 - smoothstep(0.68, 0.96, tc.a));
       col += float3(0.78,0.89,1.0)*edgeGlow*0.38*flakeF_adj;       // 枝缘冰棱透光(冷蓝)
       col += float3(0.93,0.97,1.0)*pow(NdL,12.0)*0.14*flakeF_adj;  // 柔镜面(旧pow18×0.28过锐)
      col *= uWeatherLight; // 雪flake受光基底×昼夜/天气光照 (#10077;
                            // hv3/hv0-2呼吸辉光=自发光豁免 — 风主裁决)
      // 幻晶雪(hv3): 紫青呼吸自发光 (贴图RGB已带极光渐变, 此处增强脉动; vfxD自发光)
      if(hv==3){
       float pulse=0.72+0.28*sin(uTime*2.6+vSeed*6.2832);
       col+=tc.rgb*float3(1.05,0.72,1.30)*pulse*1.42*emitGain;
      }
       // hv0-2(粉雪/棱雪/霜花)自发光 —
       // 贴图本色呼吸辉光(系数低于hv3彩光, 防
       // 默认emitGain=0.6时过曝; 0=熄灭→1.5=强辉光全程可感知)
      if(hv<3){
       float pulse=0.72+0.28*sin(uTime*2.6+vSeed*6.2832);
       col+=tc.rgb*(0.55+0.45*pulse)*emitGain*0.55;
      }
     a=clamp(tc.a*vColor.a*endFade*atmosW,0.0,1.0);
     a=min(a*1.04+0.02,1.0);                            // 冰晶存在感微增
     a=clamp(a*flakeA_adj,0.0,1.0);                     // vfxA=冰晶透感(alpha调制)
    } else if(hv<=5){
    // === 冰雹家族(hv4/5): 冰晶透感+菲涅尔高光 (原版冰模型) ===
    float aniso=pow(1.0-NdV, lerp(1.8, 0.45, clarity/1.5));
    float trans=lerp(0.15, 0.72, clarity/1.5)*aniso;
    float spec=pow(NdL, lerp(6.0, 64.0, facet/1.5))*(0.20+1.4*facet);
    float faceBand=abs(dot(normalize(vLocalPos+1e-4), float3(0.577,0.577,0.577)));
    float facetBand=pow(faceBand, lerp(0.8, 6.0, facet/1.5));
    float crack=pow(1.0-faceBand, lerp(1.2, 4.0, irreg/1.5))*irreg*0.40;
    float3 iceBody=float3(0.72,0.84,0.95);
    if(hv==5) iceBody=lerp(float3(0.80,0.76,0.98), tc.rgb, 0.5); // 辉光雹: 紫冰
    else      iceBody=lerp(iceBody, tc.rgb, 0.35);
   float lit=lerp(0.35, 0.95, NdL);
   col=iceBody*(lit*0.55+0.25+0.35*facetBand);
   col+=iceBody*trans*1.1;
    col+=float3(0.92,0.97,1.0)*spec;
    col=lerp(col, col*float3(0.70,0.78,0.92), crack);
    col*=uWeatherLight; // 冰雹受光基底×昼夜/天气光照 (#10077;
                        // hv4/5呼吸辉光=自发光豁免 — 风主裁决)
    // 辉光雹(hv5): 内芯呼吸辉光 (自发光玄幻语义; hv3已移flake billboard分支; vfxD自发光)
    if(hv==5){
     float pulse=0.72+0.28*sin(uTime*2.6+vSeed*6.2832);
     float3 fant=float3(0.72,0.48,0.96);
     float inner=pow(1.0-NdV,1.4)*0.55+pow(faceBand,3.0)*0.30;
     col+=fant*inner*pulse*(0.85+0.5*vGlow)*1.42*emitGain;
    }
    // hv4(圆砾雹)内芯辉光 —
    // 冰蓝本色呼吸内芯, 系数与hv5同档(冰感冷光, 非玄幻紫)
    if(hv==4){
     float pulse=0.72+0.28*sin(uTime*2.6+vSeed*6.2832);
     float inner4=pow(1.0-NdV,1.4)*0.55+pow(faceBand,3.0)*0.30;
     col+=float3(0.80,0.90,1.0)*inner4*pulse*emitGain*0.9;
    }
    a=clamp(vColor.a*endFade*(0.78+0.18*(1.0-trans*0.5))*atmosW,0.0,1.0);
  } else {
   // === 陨石家族(hv6-9): 岩壳贴图自发光 + 灼热边缘辉光 ===
   // vfxA=岩壳亮度对比 / vfxB=灼热rim强度 / vfxD=ember自发光脉动
   // 岩壳提亮到可见暗红棕
   // (黑底上只剩少数饱和亮点的问题); 自发光语义: 基底+0.38含微弱内部辉光;
   // ember阈降吸入更多裂纹纹理, rim1.8加宽灼热边
   float litM=lerp(0.34, 0.95, NdL) * metR_adj;
     // 4陨石观感分化: 独立基底色调×暗度
     //   hv6陨铁=铁灰+橙灼热边 / hv7熔岩核=暗黑壳+橙红裂纹 / hv8暗星尘=小青暗+微青光 / hv9焰星=黄焰
    float3 baseMul = float3(1.0,1.0,1.0); float baseDark = 1.0;
    if(hv==6){ baseMul=float3(0.80,0.78,0.80); baseDark=0.92; }
    else if(hv==7){ baseMul=float3(0.58,0.42,0.36); baseDark=0.60; }
    else if(hv==8){ baseMul=float3(0.60,0.64,0.72); baseDark=0.48; }
    else if(hv==9){ baseMul=float3(1.00,0.88,0.60); baseDark=1.00; }
    col=tc.rgb*baseMul*(litM*1.05+0.38*baseDark);
   // 激波迎风白炽 (物理正确: 火流星本体=光源, 迎速度方向被等离子激波
   // 加热至白炽 — 翻滚时白炽区随法线流动=真实烧蚀呼吸感; 静止/慢速无激波)
   {
    float2 vv2=vVel.xy; float spdS=length(vv2);
    if(spdS>40.0){
     float windDot=max(0.0, dot(normalize(vNormalVS.xy+float2(1e-4,1e-4)), vv2/spdS));
     float heatK=clamp(spdS/400.0, 0.0, 1.0);
     float shock=pow(windDot, 2.2)*heatK;
       float shockMul = (hv==8) ? 0.9 : 1.5;              // hv8暗星尘白炽减半防白球化
      col+=float3(1.00,0.90,0.66)*shock*shockMul;           // 迎风白炽核
     col+=float3(1.00,0.55,0.18)*pow(windDot,1.1)*heatK*0.8; // 橙焰过渡带
    }
   }
   // 熔流沟壑自发光脉动: 高亮贴图像素=熔流纹权重
   float lum=dot(tc.rgb,float3(0.299,0.587,0.114));
   float ember=smoothstep(0.20, 0.62, lum);
    float pulse=0.70+0.30*sin(uTime*3.4+vSeed*6.2832+(float)hv);
    float emberMul = (hv==8) ? 0.55 : (hv==7) ? 1.25 : 1.0; // hv8微光/hv7裂纹光强调
    float3 emberC = (hv==7) ? float3(1.30,0.55,0.18) : float3(1.0,1.0,1.0); // hv7裂纹=橙红熔流
    col+=tc.rgb*emberC*ember*pulse*1.45*emitGain*emberMul;
    // 边缘灼热rim (进入大气层燃烧感)
    float rimE=pow(1.0-NdV,1.8);
    float3 rimC=(hv==8)?float3(0.30,0.62,0.95):(hv==7)?float3(1.00,0.42,0.12):(hv==9)?float3(0.98,0.74,0.28):float3(0.98,0.44,0.14);
    float rimMul = (hv==8) ? 0.55 : 1.0;                    // hv8暗星尘rim收敛
    col+=rimC*rimE*(0.60+0.80*ember)*pulse*metF_adj*rimMul;
   col*= (0.9+0.5*vGlow);
    a=clamp(vColor.a*endFade*(0.90+0.08*ember)*atmosW,0.0,1.0);
    col=clamp(col, 0.0, 1.65);   // 保留过驱动HDR亮点但限制爆白(激波白炽1.6)
    // (陨石=灼热发光体, 不乘昼夜/天气光照 — #10077 风主: 自发光不随昼夜变暗)
   }
  if(a<0.005)discard;
  fragSet(float4(col*a,a));
  return;
 }
 if(vTexIdx>=0&&vTexIdx<uAtlasCount){float4 aa=uAtlasUVs[vTexIdx];uv=lerp(aa.xy,aa.zw,uv);}
  float4 tc=uTextureAtlas.Sample(s0, float3(uv, (vTexIdx>=0&&vTexIdx<uAtlasCount)?(float)uAtlasPages[vTexIdx]:0.0));
  float a=tc.a*vColor.a*endFade*atmosW;
   // 纸片深度pass cutout — 不透明材质(a≥0.5)写深度硬遮挡(顺序无关,
   // 防深折V形粒子间bitonic排序翻转闪烁); 淡入淡出/半透明片元不写深度
   if(uPaperDepthPass==1 && a<0.5) discard;
   float3 col;
   if(vAtlasColor!=0){
       col=tc.rgb;
   }else{
      float texLum=dot(tc.rgb,float3(0.299,0.587,0.114));
      col=vColor.rgb*(0.3+texLum*0.7);
      col=lerp(col,tc.rgb*vColor.rgb*1.8,0.25);
  }
   // 叶/瓣等非昆虫实体mesh: 简单光照(master分支方式), 不走PBR
    // vRim掠射角因子与光照参数无关, vLight=0时vRim>0 → 边缘残亮;
    // rim受vLight门控(光照全关→全黑, 同鱼分支lightGate语义)
    float litGateG = smoothstep(0.0, 0.06, vLight);
    if(vAtlasColor!=0){ col=tc.rgb*(vLight+vRim*litGateG)*1.15; }
    else{ float tl=dot(tc.rgb,float3(0.299,0.587,0.114)); col=vColor.rgb*(0.25+tl*0.75)*(vLight+vRim*litGateG); col=lerp(col,tc.rgb*vColor.rgb*2.0,0.3); }
    col*=uWeatherLight; // 叶/瓣/纸片受光×昼夜/天气光照 (#10077; vGlow发光豁免)
    if(vGlow>0.0){col+=tc.rgb*vGlow*0.5;col*=(0.85+vBlink*0.15);}
    // 彩纸屑每片随机色相注入点 — 必须在col最终赋值(上两行)之后,
    // 否则会被光照赋值覆盖=注入无效
   // @LUA_INJECT:fs_paper_color
   // 透明discard在注入后: 注入可覆写a(粒子alpha全权, tc.a仅质感)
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
    vLocalPos=i.vLocalPos; vNormalVS=i.vNormalVS; vNormalTrueVS=i.vNormalTrueVS;
    vTangentVS=i.vTangentVS; vBitangentVS=i.vBitangentVS; vSplash=i.vSplash;
    vVel=i.vVel; vSeed=i.vSeed; vFishFin=i.vFishFin; vMeshPos=i.vMeshPos;
    vAge=i.vAge; vInitLife=i.vInitLife; vImpact=i.vImpact; vImpactStr=i.vImpactStr;
    vEmLight=i.vEmLight; vEmAniso=i.vEmAniso; vCamPitch=i.vCamPitch;
    vEmNormal=i.vEmNormal; vWindDrv=i.vWindDrv; vWindDir=i.vWindDir;
    vUnder=i.vUnder;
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








