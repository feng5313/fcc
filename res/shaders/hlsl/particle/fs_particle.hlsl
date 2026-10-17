// ============================================================================
// hlsl/particle/fs_particle.hlsl — billboard pass 片元着色器
// (DX11 移植自 glsl/particle/fs_particle.glsl, 逐段忠实转换)
// ============================================================================
// 绑定 (规范表2A/2C/2D):
//   t32 Texture2DArray uTextureAtlas  — 分页atlas(层=页) (GL unit0), 采样 s0(linear+clamp)
//   t34 Texture2D       uAtmosMask    — 大气/障碍mask (GL unit2), 采样 s0
//   t14 StructuredBuffer<int> uAtlasPages — 槽→页号 (GL binding14; uniform数组512int打爆常量寄存器)
//   b2  cbuffer ParticleBBFS — 松散 uniform 并入 (见下方 C++ struct)
// MRT (规范: GL location0/1 → SV_Target0/1):
//   fragColor → oCol : SV_Target0 (水上层), fragUnder → oFish : SV_Target1 (水下折射层)
//   gl_FragCoord → SV_Position 输入(像素中心+0.5两侧一致, 不做y翻转 — 集成期统一裁定)
// ----------------------------------------------------------------------------
// b2 等价 C++ struct (particle_dx11_bindings.h 收录, 布局逐字段一致):
//   struct alignas(16) ParticleBBFSParams {
//       float uTypeVfx[64][4];                       // reg    0..1023
//       float uTypeLight[64][4];                     // reg 1024..2047
//       float uTypeAniso[64][4];                     // reg 2048..3071
//       float uTypeNormalWind[64][4];                // reg 3072..4095
//       float uAtlasUVs[512][4];                     // reg 4096..9215
//       float uLtGlow[3]; float _p0;                 // reg 9216
//       float uScreenSize[2]; float uTime; float _p1;// reg 9217
//       float uEnvWind[2]; float uAtmosCenter[2];    // reg 9218
//       float uAtmosDisp[2]; float uAtmosCosSin[2];  // reg 9219
//       int   uAtlasCount; int uAtmosMode; int uMaskUvLocal; int _p2; // reg 9220
//       int   uTexBaseArr[16][4];                    // reg 9221..9236 (64 int 按4/reg打包)
//   };
// ============================================================================
Texture2DArray uTextureAtlas : register(t32);
Texture2D       uAtmosMask   : register(t34);
StructuredBuffer<int> uAtlasPages : register(t14);
SamplerState s0 : register(s0);   // linear + clamp (规范表2D)

cbuffer ParticleBBFS : register(b2) {
    float4 uTypeVfx[64];       // per-type A/B/C (含type16昆虫; [64]动态类型)
    float4 uTypeLight[64];     // [lightDirRoll, lightDirPitch, lightDirStr, envAmbientCoef]
    float4 uTypeAniso[64];     // [anisoR, anisoG, anisoB, anisoStrength]
    float4 uTypeNormalWind[64];// [normalMapEnabled(0/1), normalStrength, breezeScale, airwaveScale]
    float4 uAtlasUVs[512];     // 512槽位
    float3 uLtGlow;            // 闪电光晕色 (fl.html glowColor)
    float  _p0;
    float2 uScreenSize;
    float  uTime;
    float  _p1;
    float2 uEnvWind;           // 环境风向量 (风力滑条×风向), 火焰顺风歪斜
    float2 uAtmosCenter;
    float2 uAtmosDisp;
    float2 uAtmosCosSin;
    int    uAtlasCount;
    int    uAtmosMode;         // 0=off 1=sky 2=obstacle
    int    uMaskUvLocal;       // 1=FBO即图片矩形 (ImageArea)
    int    _p2;
    int4   uTexBaseArr[16];    // 64 int (每类型贴图基址, 变体号= vTexIdx - uTexBase[type]; 零槽位硬编码)
};
// GLSL uniform int uTexBase[64] — 按4/reg打包(规范2C), 同名访问函数保持语义
int uTexBase(int i){ return uTexBaseArr[(i) >> 2][(i) & 3]; }

// GLSL mod(a,b) → (a - b*floor(a/b)) (fmod 截断语义负数不同, 必须用左式 — 规范§4)
float glMod(float a, float b){ return a - b * floor(a / b); }

// VS 输入 (与 vs_particle.hlsl 的 PsoOut 逐字段一致; flat→nointerpolation)
struct PsoIn {
    float4 pos : SV_POSITION;
    float2 vUV : TEXCOORD0;
    float4 vColor : TEXCOORD1;
    nointerpolation int vTexIdx : TEXCOORD2;
    float vLifeRatio : TEXCOORD3;
    float vGlow : TEXCOORD4;
    float vFlipScale : TEXCOORD5;
    float vBlink : TEXCOORD6;
    float vSeed : TEXCOORD7;
    float vSplash : TEXCOORD8;
    nointerpolation uint vType : TEXCOORD9;
    nointerpolation int vAtlasColor : TEXCOORD10;
    nointerpolation float vBillRs : TEXCOORD11;
    float vUnder : TEXCOORD12;
    nointerpolation float vDust : TEXCOORD13;   // 1=昆虫星尘子粒子(vs extra3.x标志)
};

// varying 以 static 全局展开 (等价 GLSL 全局 in; 每线程私有, mainBody 入口赋值)
static float2 vUV; static float4 vColor; static int vTexIdx;
static float vLifeRatio; static float vGlow; static float vFlipScale;
static float vBlink; static float vSeed; static float vSplash;
static uint vType; static int vAtlasColor; static float vBillRs;
static float vUnder; static float vDust;
static float4 gl_FragCoord;   // = i.pos (像素中心 (x+0.5,y+0.5), 与GL一致)

// ── 海洋分层输出 (#9888 MRT): 水上/水下按 vUnder 分写 (同 fs_particle_mesh;
// additive/over 混合均为线性, 权重和=1 → 两层合成与单层等效) ──
// GLSL fragColor/fragUnder 局部输出变量 → inout 参数(早退return语义一致)
#define fragSet(c) do { float u_fs = clamp(vUnder, 0.0, 1.0); \
    fragColor = float4((c).rgb * (1.0 - u_fs), (c).a * (1.0 - u_fs)); \
    fragUnder = float4((c).rgb * u_fs, (c).a * u_fs); } while(0)

float2 fragToImageUv(){
  if(uMaskUvLocal != 0){
    // ImageArea: 粒子 FBO 与图片显示矩形 1:1; 图片 v=0 在顶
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

// GL frag → 图片 UV; mode1=天空仅云雾内可见; mode2=障碍内天气不可见
// 返回连续覆盖率 [0,1], 供柔边淡出 (禁止硬 discard 锯齿)
float atmosCoverage(uint pType){
  if(uAtmosMode == 0) return 1.0;
  float2 iu = fragToImageUv();
  bool inImg = iu.x >= 0.0 && iu.x <= 1.0 && iu.y >= 0.0 && iu.y <= 1.0;
  float m = inImg ? uAtmosMask.Sample(s0, clamp(iu, 0.0, 1.0)).r : 0.0;
  if(uAtmosMode == 1){
    if(pType != 11u) return 1.0;
    return m;
  }
  // obstacle: 雪/雨/雹/电/云雾/烟花
  // type6(鱼群)不在obstacle列表 — 鱼只受水面线框mask限制(鱼不走
  // billboard路径, 此条目为防御: 防未来billboard鱼被柔体mask错误裁切)
  if(pType!=7u && pType!=8u && pType!=9u && pType!=11u && pType!=13u) return 1.0;
  return 1.0 - m;
}

float4 sampleAtlas(float2 uv){
    if(vFlipScale<0.0) uv.x=1.0-uv.x;
    if(vTexIdx>=0 && vTexIdx<uAtlasCount){
        float4 a=uAtlasUVs[vTexIdx];
        uv=lerp(a.xy,a.zw,uv);
        float3 auv=float3(uv, (float)uAtlasPages[vTexIdx]);
        // 火星(type4)强制mip0 — 小quad下自动mip平均稀释发光核心:
        // 128px slot→16px quad (LOD≈3) 白核α1.0被4x4盒平均稀释到<0.4,
        // heatCore/additive能量同塌 = 自发光体暗淡根因;
        // mip0高频星芒在小quad自然采样丢失, 残留核心=亮度完整光点(火星即点状发光体)
        if(vType==4u) return uTextureAtlas.SampleLevel(s0, auv, 0.0);
        return uTextureAtlas.Sample(s0, auv);
    }
    return float4(1.0,1.0,1.0,1.0);
}
float3 tintCol(){
    // 随机模型用经典色(已是正值); 用户色直接用 vColor
    return max(vColor.rgb, float3(0.0,0.0,0.0));
}
// 非随机模型: 自定义色主导 (参考树叶); 随机模型保留程序化/贴图色
float3 applyUserColor(float3 baseCol){
    if(vAtlasColor != 0) return baseCol;
    if(vType==11u || vType==12u) return max(tintCol(), float3(0.02,0.02,0.02));
    // 火焰锁定模型: 自定义色主导 (含不透明度走 vColor.a)
    if(vType==10u){
        float3 t = max(tintCol(), float3(0.02,0.02,0.02));
        float tm = max(max(t.r, t.g), t.b);
        float3 tinted = t / max(tm, 1e-3) * max(dot(baseCol, float3(0.299,0.587,0.114)), 0.15);
        return lerp(baseCol, tinted, 0.78);
    }
    float lum = max(dot(baseCol, float3(0.299, 0.587, 0.114)), 0.12);
    return lerp(baseCol, tintCol() * (0.40 + 0.90 * lum), 0.90);
}

// 3D噪声公共库: hash33/perlin3D/fbm3/fbm3Rot (与cs/vs/fs_mesh同源统一)
#include "hlsl/common/noise.hlsl"
// 近似 curl / 域扭曲 (Niagara Fluids 风格涡度扰动)
float3 domainWarp(float3 p, float str){
    float n1=fbm3Rot(p);
    float n2=fbm3Rot(p+float3(17.1,31.4,5.2));
    float n3=fbm3Rot(p+float3(7.3,13.9,41.2));
    return p + str * float3(n1,n2,n3);
}
// 近似黑体辐射: t=0 暗红 → 1 亮黄白 (Niagara Temperature→Blackbody)
float3 blackbodyApprox(float t){
    t=clamp(t,0.0,1.0);
    float3 c=lerp(float3(0.05,0.0,0.0), float3(0.85,0.08,0.0), smoothstep(0.0,0.28,t));
    c=lerp(c, float3(1.0,0.35,0.02), smoothstep(0.18,0.48,t));
    c=lerp(c, float3(1.0,0.82,0.25), smoothstep(0.40,0.72,t));
    c=lerp(c, float3(1.0,0.97,0.88), smoothstep(0.65,1.0,t));
    return c;
}
float sdSegment2(float2 p, float2 a, float2 b){
    float2 pa=p-a, ba=b-a;
    float h=clamp(dot(pa,ba)/max(dot(ba,ba),1e-6),0.0,1.0);
    return length(pa-ba*h);
}
// 锥形段: 起点半径 ra → 终点 rb (分支末端必须尖灭, 禁末端更粗/硬切)
float sdSegmentTaper(float2 p, float2 a, float2 b, float ra, float rb){
    float2 pa=p-a, ba=b-a;
    float h=clamp(dot(pa,ba)/max(dot(ba,ba),1e-6),0.0,1.0);
    float r=lerp(ra, rb, h);
    return length(pa-ba*h) / max(r, 1e-4);
}
float smin2(float a, float b, float k){
    float h=clamp(0.5+0.5*(b-a)/max(k,1e-4), 0.0, 1.0);
    return lerp(b, a, h) - k*h*(1.0-h);
}
float ltHash(float n){ return frac(sin(n)*43758.5453123); }
// 六芒星 (两正三角形并), IQ 风格
float sdEqTriangle(float2 p, float r){
    const float k = 1.73205080757;
    p.x = abs(p.x) - r;
    p.y = p.y + r / k;
    if(p.x + k * p.y > 0.0) p = float2(p.x - k * p.y, -k * p.x - p.y) * 0.5;
    p.x -= clamp(p.x, -2.0 * r, 0.0);
    return -length(p) * sign(p.y);
}
float sdHexagramStar(float2 p, float r){
    return min(sdEqTriangle(p, r), sdEqTriangle(-p, r));
}


// ---- 水花: 经典玻璃折射 (通透暗体 + 稀疏尖端高光) ----
void renderSplash(inout float3 rgb, inout float alpha, float va, float vb, float vc){
    float2 p = vUV * 2.0 - 1.0;
    float t = clamp(1.0 - vLifeRatio, 0.0, 1.0);
    float fade = (1.0 - t); fade *= fade;
    float crownR = 0.12 + t * (0.42 + 0.28 * vc);
    float rad = length(p);
    float crown = exp(-pow(abs(rad - crownR) * (18.0 + 14.0 * va), 1.6)) * fade;
    float crownLift = exp(-abs(p.y - crownR * 0.35) * 6.0) * crown;
    float foam = 0.0;
    float ang = atan2(p.y, p.x);
    float spokes = 0.0;
    float tipHi = 0.0;
    for(int s=0;s<14;s++){
        float sa = float(s)*0.4488 + vSeed*0.11;
        float dAng = abs(atan2(sin(ang-sa), cos(ang-sa)));
        float dropR = 0.18 + t*(0.62+0.28*vb) * (0.5+0.5*frac(vSeed*0.07+float(s)*0.17));
        float bead = exp(-dAng*dAng*(90.0+40.0*vb)) * exp(-abs(rad-dropR)*26.0);
        float elev = exp(-max(0.0, -(p.y - dropR*0.2))*5.0);
        spokes += bead * (0.55 + 0.45 * elev);
        tipHi += pow(bead, 3.5) * elev;
        float fr = frac(sin((vSeed+float(s)*19.1)*0.013)*43758.5);
        float2 fp = float2(cos(sa),sin(sa)) * (crownR*(0.7+0.3*fr));
        foam += exp(-dot(p-fp,p-fp)*180.0) * fade * vb;
    }
    spokes *= fade * (0.7 + 1.1 * vb);
    float centerHole = smoothstep(0.08, 0.22 + 0.1*vc, rad);
    float aAcc = clamp((crown*1.4 + crownLift + spokes*1.9 + foam*0.8) * centerHole, 0.0, 1.0);
    float aniso = pow(clamp(1.0 - abs(p.y)*0.55, 0.0, 1.0), 3.5);
    float rimEdge = exp(-pow(abs(rad - crownR)*22.0, 2.0)) * fade;
    // billboard 兜底: 深色玻璃体 + 极稀刀口 (禁止 tipHi 刷白面片)
    float spec = (pow(tipHi, 4.5)*0.55 + pow(rimEdge, 5.0)*aniso*0.8);
    float3 body = float3(0.05,0.12,0.20)*(0.55+0.45*aniso);
    float bodyA = clamp(aAcc*0.28, 0.0, 0.42) * vColor.a * smoothstep(0.0, 0.05, vLifeRatio);
    float specA = clamp(spec, 0.0, 0.28) * vColor.a;
    float outA = clamp(bodyA + specA, 0.0, 0.55);
    rgb = body*bodyA + float3(0.9,0.95,1.0)*specA;
    alpha = outA;
}

// ---- 水波: 通透暗环 + 仅脊线刀口高光 ----
void renderRipple(inout float3 rgb, inout float alpha, float va, float vb, float vc){
    float2 p = vUV * 2.0 - 1.0;
    float t = clamp(1.0 - vLifeRatio, 0.0, 1.0);
    float fade = (1.0 - t);
    fade = fade * fade * (3.0 - 2.0 * fade);
    float rad = length(p);
    float aAcc = 0.0;
    float crest = 0.0;
    int rings = 2 + (int)clamp(va * 2.5, 0.0, 3.0);
    for(int k=0;k<5;k++){
        if(k >= rings) break;
        float kk = float(k);
        float ringR = 0.08 + t * (0.48 + 0.38*vc + kk*0.13);
        float ring = abs(rad - ringR);
        float sharp = 110.0 + 90.0 * vb - kk*16.0;
        float w = exp(-ring*ring*sharp) * fade * (1.0 - kk*0.18);
        w *= 0.75 + 0.45 * pow(1.0 - clamp(ring*8.0,0.0,1.0), 2.0);
        aAcc += w;
        crest += exp(-ring*ring*sharp*2.4) * fade * (1.0 - kk*0.18);
    }
    float hollow = smoothstep(0.04, 0.18 + 0.1*t, rad);
    aAcc *= hollow;
    crest *= hollow;
    float aniso = pow(clamp(1.0 - abs(p.y)*0.4, 0.0, 1.0), 3.5);
    float spec = pow(clamp(crest, 0.0, 1.0), 10.0) * aniso * 1.2;
    float3 body = float3(0.05,0.12,0.20)*(0.5+0.5*aniso);
    float bodyA = clamp(aAcc*0.26, 0.0, 0.40) * vColor.a * smoothstep(0.0, 0.04, vLifeRatio);
    float specA = clamp(spec, 0.0, 0.28) * vColor.a;
    float outA = clamp(bodyA + specA, 0.0, 0.55);
    rgb = body*bodyA + float3(0.9,0.95,1.0)*specA;
    alpha = outA;
}

// ---- 雨: Niagara 速度拉伸胶囊雨痕 (纯 SDF, 禁止贴图) ----
void renderRain(inout float3 rgb, inout float alpha){
    float va = uTypeVfx[7].x, vb = uTypeVfx[7].y, vc = uTypeVfx[7].z;
    if(vSplash > 1.5){ renderRipple(rgb, alpha, va, vb, vc); return; }
    if(vSplash > 0.5){ renderSplash(rgb, alpha, va, vb, vc); return; }
    float2 p = vUV * 2.0 - 1.0;
    // 速度拉伸胶囊: 细长雨痕
    float stretch = 2.2 + 1.6 * va;
    float2 q = float2(p.x * stretch, p.y);
    // capsule along Y
    float halfLen = 0.70;
    float2 pa = float2(q.x, clamp(q.y, -halfLen, halfLen));
    float dCap = length(q - float2(0.0, pa.y)) - (0.16 + 0.06*va);
    float body = 1.0 - smoothstep(0.0, 0.10, dCap);
    // 头端水珠
    float head = 1.0 - smoothstep(0.0, 0.14, length(float2(p.x*stretch, p.y + halfLen*0.92)) - 0.13);
    // 尾迹
    float tail = exp(-max(0.0, -p.y)*2.5) * (1.0 - abs(p.x)*stretch*0.75);
    float dens = max(max(body, head*0.95), clamp(tail*0.6,0.0,1.0));
    // 高光条 (假折射)
    float hl = exp(-length(float2(p.x*stretch*1.8, (p.y+0.15)*0.7))*22.0);
    float rim = pow(clamp(1.0 - abs(dCap)*6.0, 0.0, 1.0), 2.0) * body;
    float3 water = applyUserColor(float3(0.91,0.93,0.95));
    float3 col = water * dens;
    col += hl * float3(1.0,1.0,1.0) * 0.95;
    col += rim * water * 0.4;
    float a = dens * dens * vColor.a * smoothstep(0.0, 0.05, vLifeRatio);
    rgb = col;
    alpha = clamp(a, 0.0, 1.0);
}

// ---- 雪晶: 10种程序化风格 (真实4/卡通3/玄幻3) 纯SDF ----
// (snowFold60/snowHexR/snowSoft/snowSeg/snowDendriteArms 统一自
//  glsl/common/snow.glsl)
#include "hlsl/common/snow.hlsl"

void renderSnowFlake(inout float3 rgb, inout float alpha){
    float2 p = vUV * 2.0 - 1.0;
    float va = clamp(uTypeVfx[6].x,0.0,1.5), vb = clamp(uTypeVfx[6].y,0.0,1.5), vc = clamp(uTypeVfx[6].z,0.0,1.5);
    float r = length(p);
    if(r > 1.05){ alpha=0.0; return; }
    float ang = atan2(p.y, p.x) + uTime*(0.15+2.8*vc);
    int sv = clamp(vTexIdx - uTexBase(6), 0, 9);   // 槽位查表
    float dens = 0.0;
    float3 col = float3(0.97,0.98,0.99);
    float a6 = snowFold60(ang);
    float hr = snowHexR(ang);
    float armW = 0.028 + 0.06*va;

    if(sv==0){ // 枝状晶
        dens=snowDendriteArms(r,a6,armW);
        dens*=1.0-smoothstep(0.88,0.98,r);
        col=float3(0.96,0.975,1.0);
    } else if(sv==1){ // 扇形板 — 无外框
        float plate=pow(max(0.0,1.0-r/(0.78*hr)),0.55)*(0.5+0.35*va);
        dens=max(plate*0.55, snowDendriteArms(r,a6,armW*0.7)*plate);
        dens=max(dens,clamp(1.0-r/0.12,0.0,1.0));
        dens*=1.0-smoothstep(0.92,0.98,r);
        col=float3(0.95,0.97,1.0);
    } else if(sv==2){ // 针柱晶
        float2 q=p*float2(2.6,0.95); float pr=length(q); float pang=atan2(q.y,q.x);
        float phr=snowHexR(pang);
        float body=pow(max(0.0,1.0-pr/(0.72*phr)),0.7)*(0.7+0.3*va);
        body*=clamp(1.0-(abs(p.y)-0.72)/0.22,0.0,1.0);
        dens=max(body, snowSoft(snowFold60(pang)*pr,0.04+0.03*va)*body);
        dens*=1.0-smoothstep(0.95,1.03,pr);
        col=float3(0.94,0.96,0.99);
    } else if(sv==3){ // 星状板 — 多重分枝, 无六角框
        dens=snowDendriteArms(r,a6,armW+0.02);
        dens=max(dens,snowSoft(a6*r,0.12)*clamp(1.0-abs(r-0.72)/0.10,0.0,1.0)*0.65);
        dens*=1.0-smoothstep(0.90,0.98,r);
        col=float3(0.97,0.98,1.0);
    } else if(sv==4){ // 卡通星 — 多重分枝, 无圆框
        dens=snowDendriteArms(r,a6,0.070+0.05*va);
        dens=dens>0.28?clamp(dens*1.35,0.0,1.0):dens*0.35;
        dens*=1.0-smoothstep(0.88,0.93,r);
        col=float3(1.0,1.0,1.0);
    } else if(sv==5){ // 蓬松雪
        float fluff=pow(clamp(1.0-r/(0.42+0.22*va),0.0,1.0),1.3);
        float stub=pow(snowSoft(a6*r,0.12+0.08*va)*clamp(1.0-r/0.82,0.0,1.0),1.15)*0.85;
        dens=max(fluff,stub);
        float n=fbm3Rot(float3(p*3.5,vSeed*0.01))*0.5+0.5;
        dens*=clamp(1.0-(r-0.05-0.08*(n-0.5))/0.85,0.0,1.0);
        dens=pow(clamp(dens,0.0,1.0),0.85);
        dens*=1.0-smoothstep(0.92,0.98,r);
        col=float3(0.98,0.99,1.0);
    } else if(sv==6){ // 几何晶 — 粗分枝, 禁止描边框
        dens=snowDendriteArms(r,a6,0.040+0.025*va);
        dens=dens>0.20?clamp(dens*1.30,0.0,1.0):dens*0.35;
        dens*=1.0-smoothstep(0.95,0.99,r);
        col=float3(1.0,1.0,1.0);
    } else if(sv==7){ // 符文晶 — 无外框/符环
        dens=snowDendriteArms(r,a6,armW);
        float glow=exp(-r*r*6.0)*(0.55+0.4*vb);
        dens=max(dens,max(clamp(1.0-r/0.14,0.0,1.0),glow));
        dens*=1.0-smoothstep(0.88,0.96,r);
        col=lerp(float3(0.75,0.92,1.0),float3(0.55,0.95,1.0),clamp(glow,0.0,1.0));
    } else if(sv==8){ // 螺旋冰
        for(int i=0;i<6;i++){
            float a0=float(i)*1.0471976;
            float sa=ang-a0-r*2.8;
            sa=glMod(sa+3.14159265,6.2831853)-3.14159265;
            dens=max(dens,snowSoft(abs(sa)*r,armW+0.02)*clamp(1.0-r/0.90,0.0,1.0));
        }
        dens=max(dens,snowDendriteArms(r,snowFold60(ang+r*2.8),armW*0.55)*0.55);
        dens=max(dens,clamp(1.0-r/0.16,0.0,1.0));
        dens*=1.0-smoothstep(0.92,0.98,r);
        float hs=0.5+0.5*sin(ang*3.0+r*4.0);
        col=lerp(float3(0.55,0.75,1.0),float3(0.85,0.55,1.0),hs);
        dens=clamp(dens*1.1,0.0,1.0);
    } else { // 棱光莲 — 分枝花瓣, 无圆环框
        for(int layer=0;layer<3;layer++){
            float pa=snowFold60(ang+float(layer)*0.15);
            dens=max(dens,snowDendriteArms(r,pa,0.040-float(layer)*0.008)*(1.0-float(layer)*0.12));
        }
        dens=max(dens,clamp(1.0-r/0.12,0.0,1.0));
        dens*=1.0-smoothstep(0.94,0.99,r);
        float hue=frac(ang/6.2831853+r*0.22+0.55);
        float3 prism=float3(0.5,0.5,0.5)+0.5*cos(6.2831853*(hue+float3(0.0,0.33,0.67)));
        col=lerp(float3(0.95,0.97,1.0),prism,0.40);
        dens=clamp(dens*1.15,0.0,1.0);
    }

    float n = fbm3Rot(float3(p * 5.0, vSeed * 0.01 + uTime * 0.35)) * 0.5 + 0.5;
    float sparkle = pow(n, lerp(8.0,3.5,clamp(vb/1.5,0.0,1.0))) * (0.35 + 1.1*vb) * (0.5 + 0.5 * sin(uTime * 11.0 + vSeed));
    dens = clamp(dens * (0.75 + 1.0*va) + sparkle, 0.0, 1.0);
    dens *= (1.0 - smoothstep(0.82, 1.0, r));
    col = applyUserColor(col);
    col += sparkle * float3(1.0,1.0,1.0) * (0.6+0.8*vb);
    rgb = col * dens * (1.2 + 0.8*vb);
    alpha = clamp(dens * dens * vColor.a * smoothstep(0.0, 0.1, vLifeRatio) * (0.85+0.5*va), 0.0, 1.0);
}

// ---- 冰雹: 不规则冰砾 + 晶面高光 ----
void renderHail(inout float3 rgb, inout float alpha){
    float2 p = vUV * 2.0 - 1.0;
    float va = uTypeVfx[8].x, vb = uTypeVfx[8].y;
    // 轻微形变椭圆
    float2 q = p * float2(1.0 + 0.15*sin(vSeed), 1.0 - 0.1*cos(vSeed*1.7));
    float r = length(q);
    if(r > 1.0){ alpha=0.0; return; }
    float body = 1.0 - smoothstep(0.55, 0.92, r);
    // 晶面: 几个平面切面
    float facets = 0.0;
    for(int i=0;i<5;i++){
        float a0 = float(i)*1.2566 + vSeed*0.05;
        float2 nrm = float2(cos(a0), sin(a0));
        float d = abs(dot(q, nrm) - (0.25 + 0.15*frac(vSeed*0.03+float(i))));
        facets += exp(-d*d*(40.0+50.0*va)) * body;
    }
    float hl = exp(-length(q - float2(-0.2,0.25))*8.0) * body;
    float n = fbm3Rot(float3(q*3.5, vSeed*0.02))*0.5+0.5;
    float dens = clamp(body * (0.55 + 0.35*n) + facets*0.45 + hl*0.5, 0.0, 1.0);
    dens *= (1.0 - smoothstep(0.85, 1.0, r));
    float3 ice = applyUserColor(float3(0.93,0.94,0.96));
    rgb = ice * dens + hl * float3(1.0,1.0,1.0) * 0.6 * vb;
    alpha = dens * vColor.a * smoothstep(0.0, 0.08, vLifeRatio);
}

// ---- 闪电: 主干锥变+裂隙; 分支从节点长出且末端尖灭 ----
void renderLightning(inout float3 rgb, inout float alpha){
    // 分形闪电: 中点位移 (Midpoint Displacement) + 分支 — 参考 fl.html
    float2 p = vUV * 2.0 - 1.0;
    float va = uTypeVfx[9].x, vb = uTypeVfx[9].y, vc = uTypeVfx[9].z;
    int sv = clamp(vTexIdx - 92, 0, 9);
    float seedN = frac(vSeed * 0.013);
    float strokeId = (sv==8) ? floor(uTime * 5.0 + seedN * 3.0) : 0.0;
    float pathSeed = vSeed * 0.017 + strokeId * 19.7;
    float grow = clamp((1.0 - vLifeRatio) / 0.18, 0.0, 1.0);
    float flash = 0.72 + 0.28 * vBlink;
    float3 colCore = max(vColor.rgb, float3(0.05,0.05,0.05)); // 主颜色 = 中心热芯
    float3 colGlow = (length(uLtGlow) > 0.01) ? uLtGlow : float3(0.40, 0.58, 1.0); // 光晕颜色
    if(sv==5){ colCore=lerp(colCore, float3(0.92,0.78,1.0), 0.35); colGlow=lerp(colGlow, float3(0.55,0.25,0.95), 0.5); }
    else if(sv==6){ colCore=lerp(colCore, float3(0.75,1.0,0.95), 0.35); colGlow=lerp(colGlow, float3(0.15,0.85,0.75), 0.5); }
    if(sv==7){
        float r=length(p);
        float dens=exp(-r*r*9.0)*1.2+exp(-r*r*2.5)*0.22;
        dens*=(1.0-smoothstep(0.65,0.95,r))*flash;
        dens*=smoothstep(0.0,0.04,vLifeRatio)*lerp(1.0,0.1,pow(1.0-vLifeRatio,1.2));
        rgb=min(colCore * 1.15, float3(1.5,1.5,1.5));
        alpha=clamp(dens*0.75,0.0,0.95)*vColor.a; return;
    }
    if(sv==4){
        float densS=0.0;
        for(int k=0;k<5;k++){
            float fk=float(k);
            float hx=ltHash(pathSeed+fk*13.1);
            float2 aa=float2((hx-0.5)*1.4, 0.85-fk*0.28);
            float2 bb=aa+float2((ltHash(hx*5.0)-0.5)*0.55, -0.35-0.1*hx);
            densS+=exp(-sdSegment2(p,aa,bb)*sdSegment2(p,aa,bb)*80.0)*0.85;
        }
        densS*=flash*(1.0-smoothstep(0.85,1.0,max(abs(p.x),abs(p.y))));
        densS*=smoothstep(0.0,0.04,vLifeRatio)*lerp(1.0,0.1,pow(1.0-vLifeRatio,1.2));
        rgb=min(colGlow*0.70+colCore*0.45, float3(1.15,1.15,1.15));
        alpha=clamp(densS*0.68,0.0,0.92)*vColor.a; return;
    }

    float2 startPt = (sv==2) ? float2(-0.92, 0.0) : float2(0.0, 0.96);
    float2 endPt   = (sv==2) ? float2( 0.92, 0.0) : float2(0.0,-0.96);
    // fl.html 参数: A=粗细(1-10) B=抖动(10-300) C=分支(0-1) W=深度(1-8)
    // 主干固定 32 段(深度5)以保证 FS 可编译; UI 深度只放大抖动/分支数
    float lineW = clamp(va, 1.0, 10.0);
    float uiDepth = clamp(uTypeVfx[9].w, 1.0, 8.0);
    float displace0 = (clamp(vb, 10.0, 300.0) / 150.0) * 0.55 * ((sv==3) ? 0.35 : 1.0);
    displace0 *= lerp(0.55, 1.35, clamp((uiDepth - 1.0) / 7.0, 0.0, 1.0));
    float branchProb = clamp(vc, 0.0, 1.0);
    if(sv==1 || sv==9) branchProb = max(branchProb, min(branchProb + 0.25, 1.0));

    // ---- 主干: 中点位移 深度5 → 32 段 (常量循环, 禁动态大数组) ----
    const int N = 32;
    float2 pts[33];
    pts[0] = startPt; pts[N] = endPt;
    float disp = displace0;
    for(int level=0; level<5; level++){
        int step = N >> level;
        int halfStep = step >> 1;
        for(int i=0; i<N; i+=step){
            float2 a = pts[i], b = pts[i+step];
            float2 mid = 0.5 * (a + b);
            float2 d = b - a;
            float len = max(length(d), 1e-5);
            float2 nrm = float2(-d.y, d.x) / len;
            float h = ltHash(pathSeed + float(level) * 17.13 + float(i) * 3.71);
            pts[i+halfStep] = mid + nrm * ((h - 0.5) * 2.0 * disp);
        }
        disp *= 0.5;
    }

    float dRaw = 1e5;
    float dNorm = 1e5;
    int nShow = max((int)(grow * float(N) + 0.5), 1);
    float thickMul = lineW / 2.0;
    for(int i=0; i<N; i++){
        if(i >= nShow) break;
        float along = float(i) / float(N);
        float thick = lerp(0.028, 0.008, pow(along, 0.75)) * thickMul;
        float d = sdSegment2(p, pts[i], pts[i+1]);
        dRaw = min(dRaw, d);
        dNorm = smin2(dNorm, d / max(thick, 1e-4), 0.12);
    }

    // ---- 分支: 最多5条, 各 8 段 ----
    int nBranch = clamp((int)(branchProb * 6.0 + 0.5), 0, 5);
    const int BN = 8;
    for(int b=0; b<5; b++){
        if(b >= nBranch) break;
        float hb = ltHash(pathSeed + 71.0 + float(b) * 13.7);
        if(hb > branchProb) continue;
        int idx = 2 + (int)(ltHash(pathSeed + 5.0 + float(b) * 9.1) * 28.0);
        idx = clamp(idx, 1, N - 1);
        if(float(idx) > float(nShow)) continue;
        float2 bStart = pts[idx];
        float2 tang = normalize(pts[min(idx+1, N)] - pts[max(idx-1, 0)] + float2(1e-4,1e-4));
        float ang = (ltHash(pathSeed + 21.0 + float(b) * 7.3) - 0.5) * 1.55;
        float ca = cos(ang), sa = sin(ang);
        float2 bDir = float2(tang.x * ca - tang.y * sa, tang.x * sa + tang.y * ca);
        float trunkLen = length(endPt - startPt);
        float bLen = trunkLen * (0.28 + 0.42 * ltHash(pathSeed + 33.0 + float(b)));
        float2 bEnd = bStart + bDir * bLen;

        float2 bp[9];
        bp[0] = bStart; bp[BN] = bEnd;
        float bdisp = displace0 * 0.8;
        for(int level=0; level<3; level++){
            int step = BN >> level;
            int halfStep = step >> 1;
            for(int i=0; i<BN; i+=step){
                float2 a = bp[i], bb = bp[i+step];
                float2 mid = 0.5 * (a + bb);
                float2 d = bb - a;
                float len = max(length(d), 1e-5);
                float2 nrm = float2(-d.y, d.x) / len;
                float h = ltHash(pathSeed + 100.0 + float(b) * 20.0 + float(level) * 8.0 + float(i));
                bp[i+halfStep] = mid + nrm * ((h - 0.5) * 2.0 * bdisp);
            }
            bdisp *= 0.5;
        }
        float bGrow = clamp((grow * float(N) - float(idx)) / max(float(N) * 0.2, 1.0), 0.0, 1.0);
        int bShow = max((int)(bGrow * float(BN) + 0.5), 0);
        for(int i=0; i<BN; i++){
            if(i >= bShow) break;
            float along = float(i) / float(BN);
            float thick = lerp(0.016, 0.0025, pow(along, 0.65)) * thickMul * 0.65;
            float d = sdSegment2(p, bp[i], bp[i+1]);
            dRaw = min(dRaw, d);
            dNorm = smin2(dNorm, d / max(thick, 1e-4), 0.10);
        }
    }

    // 热芯宽度 = 3 像素 (直径); UV 半宽 = 1.5 / billboardPx
    float pxUV = 1.5 / max(vBillRs, 1.0);
    float hot = 1.0 - smoothstep(0.0, pxUV, dRaw);
    float core = exp(-dNorm * dNorm * 3.5) * 1.40;
    float glow = exp(-dNorm * 0.90) * 0.55;
    float dens = (core * 1.35 + glow) * flash;
    dens = max(dens, hot * 1.85);
    float edge = 1.0 - smoothstep(0.82, 0.995, max(abs(p.x), abs(p.y)));
    dens *= edge * edge;
    dens *= smoothstep(0.0, 0.03, vLifeRatio) * lerp(1.0, 0.12, pow(1.0 - vLifeRatio, 1.15));
    if(dens < 0.008){ alpha = 0.0; return; }
    // 芯=主颜色, 晕=光晕颜色 (禁 applyUserColor 把芯洗成白/把晕染成主色)
    float3 col = lerp(colGlow, colCore, clamp(core / (core + glow + 1e-4), 0.0, 1.0));
    col = lerp(col, colCore * 1.25, hot * 0.65);
    rgb = min(col * flash * (1.0 + 0.35 * hot), float3(1.55,1.55,1.55));
    alpha = clamp(dens * 0.96, 0.0, 1.0) * vColor.a;
}

// ---- 火焰: 2D 泪滴火舌 (风偏在 VS 顶点剪切; FS 只画直立 UV, 禁空画布逆剪切) ----
// 火焰强度(vfxA)=0 → 几乎无火; sv4烛火/sv5喷枪/sv8喷射火舌特化形态
void renderFire(inout float3 rgb, inout float alpha){
    float2 q = vUV * 2.0 - 1.0;
    if(vFlipScale<0.0) q.x = -q.x;
    int sv = clamp(vTexIdx - uTexBase(10), 0, 9);  // 槽位查表
    float vfxA = clamp(uTypeVfx[10].x, 0.0, 1.5);
    float fA = clamp(vfxA / 0.9, 0.0, 1.67);          // 1=默认(0.9)
    // 强度→火体存在度: 0=几乎无火(残余0.10), 0.3=约六成, 默认=满
    float stren = 0.10 + 0.90 * pow(smoothstep(0.0, 0.3, vfxA), 1.6);
    float fInt = 0.65 + 0.90 * vfxA;
    float fTurb = 0.45 + 1.20 * uTypeVfx[10].y;
    // 热度滑块全区间有效 — fHeat映射到温度因子区间
    // (0.40~1.00 全程未饱和, 相加式在默认0.75即饱和使上半程滑块无效)
    float fHeat = 0.40 + 0.60 * uTypeVfx[10].z;   // 0.40~1.00 全程未饱和
    // sv8主体形态噪声略压 (平直射流); 湍流滑条仍全幅驱动尖端摆动/闪烁
    float fTurbBody = (sv==8) ? fTurb * 0.70 : fTurb;
    float tAnim = uTime * (1.6 + 0.9*fTurb) + vSeed * 0.01;
    float fat=1.0, tip=0.12, lean=0.0, lobes=1.0, baseW=1.0;
    if(sv==0){ fat=1.55; tip=0.18; baseW=1.35; }
    else if(sv==1){ fat=0.42; tip=0.06; lean=0.08; }
    else if(sv==2){ fat=0.95; tip=0.14; baseW=1.1; }
    else if(sv==3){ fat=1.85; tip=0.22; lobes=2.2; }
    else if(sv==4){ fat=0.78; tip=0.16; baseW=1.30; }   // 烛火: 圆润泪滴(带焰层厚度)
    else if(sv==5){ fat=0.95; tip=0.18; baseW=1.25; }   // 喷枪: 锥形(带焰层厚度)
    else if(sv==6){ fat=0.70; tip=0.10; }
    else if(sv==7){ fat=1.40; tip=0.35; baseW=1.5; }
    else if(sv==8){ fat=0.45; tip=0.05; baseW=1.05; lean=0.02; } // 喷射火舌: 细长平直
    else { fat=2.10; tip=0.28; baseW=1.8; lobes=2.5; }
    // sv4烛火: 摆动再压; sv5/8 主体稳 — 尖端风力/风力湍流全在 VS
    float swayMul = (sv==4) ? 0.12 : (sv==5 || sv==8) ? 0.22 : 1.0;
    float tFlick = uTime * (0.5 + 0.8 * fTurb) + vSeed * 0.01;

    // 种差微倾 (非环境风); 环境风已由 VS 平行四边形承担
    q.x += lean * q.y;
    float yRoot = clamp((q.y + 1.0) * 0.5, 0.0, 1.0);
    float nW = perlin3D(float3(q.x*2.2, q.y*1.4 - tFlick, vSeed*0.01));
    float nW2 = perlin3D(float3(q.x*3.1+4.0, q.y*2.0 - tFlick*1.3, vSeed*0.02));
    // sv4禁横向扰动(撕双尖); sv5/8 仅尖端横向湍流 — 主体不歪、湍流滑条明显
    float fadeT = clamp(vLifeRatio / 0.25, 0.0, 1.0);
    bool candleFire = (sv==4);
    bool narrowFire = (sv==4 || sv==5); // 实心密度/禁圆UV裁切
    float swayFade = (candleFire && fadeT < 1.0) ? fadeT : 1.0;
    if(sv==5 || sv==8){
        // 尖端风偏/风力湍流全在VS; FS禁用火焰湍流冒充风力湍流乱摆
        q.y += nW2 * 0.015 * fTurb * swayMul; // 仅纵向微颤(火焰自身形态), 禁横向
    } else if(!candleFire){
        q.x += nW * (0.10 + 0.12*fTurbBody) * (0.4+0.6*yRoot) * swayMul * swayFade;
        q.y += nW2 * 0.04 * fTurbBody * swayMul * swayFade;
    } else {
        q.y += nW2 * 0.02 * fTurb * swayMul * swayFade; // 烛火仅纵向微颤
    }

    // vFire底部无圆形边界: 底宽封顶0.96(禁超UV外缘→圆形裁切线), 底部向内收窄,
    // 裂瓣全高作用抵消平底感; 篝火/野火/余烬/地火丛(0/3/7/9)裂瓣加强+种差微倾
    float botTaper = lerp(0.78, 1.0, smoothstep(-1.0, -0.35, q.y)); // 底部内收22%
    // 强度低→火体整体收窄 (仅剩豆大残焰)
    botTaper *= lerp(0.25, 1.0, clamp(stren*1.25, 0.0, 1.0));
    float yN = clamp((q.y + 1.0) * 0.5, 0.0, 1.0);
    float halfW = min(lerp(0.55 * fat * baseW, tip, pow(yN, 0.62)), 0.96) * botTaper;
    float lobesF = lobes;
    if(sv==0) lobesF = 2.6;       // 篝火
    else if(sv==3) lobesF = 3.2;  // 野火
    else if(sv==7) lobesF = 2.4;  // 余烬
    else if(sv==9) lobesF = 3.4;  // 地火丛
    if(lobesF > 1.1){
        float lobe = 0.55 + 0.45*sin(q.x * (3.0+lobesF) + vSeed*0.1 + tFlick*0.7);
        halfW *= lerp(0.68, 1.22, lobe); // 裂瓣挖深: 底部不再是连续圆弧
    }
    // 喷枪(sv5)/喷射火舌(sv8): 均匀锥形轮廓 (半宽沿高度近线性收窄)
    if(sv==5)  halfW = lerp(0.75, 0.16, pow(yN, 0.85)) * botTaper;
    if(sv==8)  halfW = lerp(0.42, 0.06, pow(yN, 0.80)) * botTaper;
    float xd = abs(q.x) / max(halfW, 1e-3);
    // sv4边缘软化 — 截止带1.30 (窄焰体禁硬截止, 噪声扰动下硬缘=撕缺口)
    float bodyCut = (sv==4) ? 1.30 : 1.05;
    float body = 1.0 - smoothstep(0.55, bodyCut, xd);
    body *= smoothstep(-1.05, -0.55, q.y);
    body *= (1.0 - smoothstep(0.08 + tip*0.75, 1.02, q.y));
    // 烛火(sv4): 底部即全宽 (烛芯上直接起焰, 无下方渐宽)
    if(sv==4) body *= smoothstep(-1.15, -0.80, q.y);

    float n = fbm3Rot(float3(q.x*(2.4/max(fat,0.2)), q.y*1.8 - tFlick*(1.8+0.6*fTurb), vSeed*0.03))*0.5+0.5;
    float n2 = perlin3D(float3(q.x*3.5, q.y*2.5 - tFlick*2.2, 9.0))*0.5+0.5;
    float gas;
    if(narrowFire){
        // 完全实心 — 密度镂空致双尖/分裂 (纹理改在颜色阶段做)
        gas = 1.0;
    } else {
        gas = lerp(0.08, 1.15, pow(smoothstep(0.20, 0.72, n), 1.25)) * lerp(0.50, 1.15, n2);
        if(sv==7) gas *= lerp(0.15, 1.0, smoothstep(0.35, 0.80, n2));
        if(sv==8) gas = lerp(0.35, 1.2, smoothstep(0.25, 0.65, n));
    }
    float dens = body * gas;
    // 火焰强度→密度乘子 (0=几乎无火)
    dens *= stren;
    // UV 圆角淡出 — sv4/sv5禁圆形裁切 (尖端窄时圆mask先切两侧→双尖)
    // 轮廓已由 body+tip 收口; 底部圆裁切由 botTaper/body 承担
    if(!narrowFire){
        float2 uvEdge = vUV * 2.0 - 1.0;
        float uvEdgeY = (uvEdge.y < 0.0) ? uvEdge.y * 0.55 : uvEdge.y * 0.92;
        dens *= 1.0 - smoothstep(0.92, 1.0, length(float2(uvEdge.x, uvEdgeY)));
    }
    // 寿命后 1/4 淡出
    if(narrowFire){
        // 仅尖端→根部收缩 — 禁 fadeT 全幅透明化(镂空放大=左右分裂)
        dens *= 1.0 - smoothstep(fadeT, fadeT + 0.08, yN);
        dens *= lerp(0.35, 1.0, fadeT); // 整体渐暗但保持连通
    } else {
        dens *= fadeT;
    }
    dens = max(dens, 0.0);

    // === 焰层分离 — 内焰最亮 / 外焰较暗 / 焰心暗核 (根部, 仅颜色+温度) ===
    // 暗核限根部水滴域; 禁偏移亮环/禁dens凹坑/禁圆形UV → 不可劈裂
    float outerMix = clamp((xd - 0.55) / 0.45, 0.0, 1.0);
    float coreMix = 0.0;
    if(narrowFire){
        float coreAy = clamp(1.0 - yN / 0.28, 0.0, 1.0);
        float coreRx = 0.42 * sqrt(max(coreAy, 1e-4));
        coreMix = 1.0 - smoothstep(coreRx * 0.55, coreRx, xd);
        coreMix *= step(1e-4, coreAy);
        coreMix *= smoothstep(0.10, 0.35, vLifeRatio) * fadeT;
    }
    float tempShift = 0.0;
    if(narrowFire){
        // 仅根部暗核(coreMix²)+外缘降温 — 禁innerWarm(xd=0冷谷=尖端双尖)
        tempShift = -0.32 * coreMix * coreMix - 0.18 * outerMix;
        dens *= lerp(1.0, 0.78, outerMix);
        dens *= lerp(1.0, 0.85, clamp((xd - 0.90) / 0.10, 0.0, 1.0));
    }

    float axis = exp(-(xd*xd)*1.8);
    float temp = clamp((0.10+dens*0.85)*(0.50+0.55*(-q.y+0.1)+0.30*axis)*fHeat, 0.0, 0.92);
    if(sv==4){
        // 烛火温度场: 峰值在中下芯部 (q.y≈-0.15); 无轴心加温项(轴心升温会抵消焰心暗核)
        temp = clamp((0.12+dens*0.88)*(0.42+0.75*(1.0-abs(q.y+0.15)))*fHeat, 0.0, 0.92);
    }
    temp = clamp(temp + tempShift, 0.0, 0.95);
    float3 bb = blackbodyApprox(temp);
    if(sv==4){
        // 烛火: 内焰最亮(亮黄) / 外焰较暗(橙) / 焰心最暗(暗红芯)
        // 高温色增黄饱和 — 烛焰黄 (1.0,0.78,0.24)
        bb = lerp(lerp(float3(0.55,0.14,0.01), float3(1.0,0.72,0.22), temp),
                 float3(1.0,0.78,0.24), smoothstep(0.40, 0.85, temp));
        // 焰心暗核 (淡出时coreMix已×fadeT²早收敛)
        bb = lerp(bb, float3(0.85,0.45,0.10), coreMix * 0.58);
        // 外焰压暗 (较内焰暗)
        bb = lerp(bb, bb * 0.62, outerMix * 0.75);
    }
    else if(sv==5){
        // 喷枪火焰: 内焰最亮(亮蓝) / 外焰较暗(中蓝) / 焰心最暗(深蓝暗核)
        // 高温色增蓝饱和 — 射流亮蓝 (0.42,0.68,1.0)
        bb = lerp(lerp(float3(0.04,0.12,0.70), float3(0.22,0.52,1.0), temp),
                 float3(0.42,0.68,1.0), smoothstep(0.45, 0.90, temp));
        // 焰心暗核 (淡出时coreMix已×fadeT²早收敛)
        bb = lerp(bb, float3(0.16,0.34,0.78), coreMix * 0.58);
        // 外焰压暗 (较内焰暗)
        bb = lerp(bb, bb * 0.62, outerMix * 0.75);
    }
    else if(sv==6) bb=lerp(float3(0.9,0.35,0.05), float3(1.0,0.97,0.88), temp);
    else if(sv==7) bb=lerp(float3(0.45,0.10,0.02), float3(1.0,0.40,0.06), temp);

    float3 col = bb * (1.10 + 0.90*fInt);
    // sv4/sv5 禁 col 硬clamp — 焰层渐变由bb温度场表达, clamp会压平成实心单色
    if(sv==8) col = min(col, float3(1.10, 0.68, 0.22)); // 喷射火舌: 更高色温上限
    else if(sv==4) col *= 0.80 * lerp(0.94, 1.0, n * 0.20); // 纹理只改色, 不动密度
    else if(sv==5) col *= 0.50 * lerp(0.96, 1.0, n2 * 0.15);
    else col = min(col, float3(1.05, 0.72, 0.28) * (0.85+0.35*fInt));
    if(vAtlasColor==0) col = applyUserColor(col);
    rgb = col;
    // 强度0: alpha也随stren压低 → 几乎无火
    alpha = clamp(dens * 1.25 * vColor.a, 0.0, 0.99);
}

// ---- 体积火/汽/烟: 纯 FBM 射线步进 (禁止 2D 贴图遮罩) ----
void volumetricRaymarch(inout float3 rgb, inout float alpha){
    float2 p = vUV * 2.0 - 1.0;
    if(vFlipScale<0.0) p.x = -p.x;
    if(vType==10u){ renderFire(rgb, alpha); return; }

    // 蒸汽体积域 (type12烟雾不走billboard, 无需分支)
    float3 scale = (vType==10u) ? float3(1.55, 0.78, 1.55) :
                 float3(1.05, 0.85, 1.05);
    if(vType==10u){
        int fsv=clamp(vTexIdx-102,0,9);
        if(fsv==1||fsv==8) scale=float3(2.10,0.70,2.10);
        else if(fsv==0||fsv==3) scale=float3(1.35,0.82,1.35);
        else if(fsv==9||fsv==7) scale=float3(1.20,0.90,1.20);
    }
    float2 pe = p * scale.xy;
    float rr = length(pe);
    // 火: 软边界, 绝不硬 return 出椭圆剪影
    float edgeCut = (vType==10u) ? 1.05 : 1.08;
    if(vType!=10u && rr > edgeCut){ alpha=0.0; return; }
    float zHalf = (vType==10u)
        ? lerp(0.55, 1.0, 1.0 - smoothstep(0.15, 1.0, rr)) * 0.95
        : sqrt(max(0.0, 1.0 - min(rr*rr/(edgeCut*edgeCut), 1.0)));
    float3 seedOff = float3(frac(vSeed*0.013)*50.0, frac(vSeed*0.029)*50.0, frac(vSeed*0.071)*50.0);
    float lifeFade = smoothstep(0.0,0.07,vLifeRatio)*smoothstep(0.0,0.18,1.0-vLifeRatio*0.08);
    if(vType==11u||vType==12u){
        // 寿命前25%淡入 / 后25%淡出 (线性; 与 mesh FS 一致)
        float ageN=clamp(1.0-vLifeRatio,0.0,1.0);
        lifeFade=clamp(ageN/0.25,0.0,1.0)*clamp(vLifeRatio/0.25,0.0,1.0);
    }

    const int STEPS = 16;
    const int LSTEPS = 4;
    float stepLen = (2.0 * zHalf) / float(STEPS);
    float3 pos = float3(pe, zHalf);
    float3 accum = float3(0.0,0.0,0.0);
    float transm = 1.0;
    float tAnim = uTime;
    float3 Ldir = normalize(float3(0.35, 0.85, 0.4));
    float lStep = 0.11;

    for(int i=0;i<STEPS;i++){
        if(transm < 0.008) break;
        float shell = 1.0 - length(float3(pos.x*scale.x, pos.y*scale.y, pos.z*scale.z));
        shell = clamp(shell, 0.0, 1.0);
        shell = shell*shell*(3.0-2.0*shell);
        // 火: 不靠椭球 shell 剪影(会成实心椭圆球); 烟/汽仍用 shell
        if(vType!=10u && shell < 0.001){ pos.z -= stepLen; continue; }

        float dens = 0.0;
        float3 emit = float3(0.0,0.0,0.0);
        float absorb = 0.0;
        float3 albedo = float3(1.0,1.0,1.0);

        if(vType==10u){
            // 泪滴火舌: 底宽顶尖 + 强噪声镂空 (禁实心椭圆/平头棍)
            int sv = clamp(vTexIdx-102, 0, 9);
            float fInt = 0.7 + 1.15 * uTypeVfx[10].x;
            float fTurb = 0.5 + 1.5 * uTypeVfx[10].y;
            float fHeat = 0.6 + 1.0 * uTypeVfx[10].z;
            float fat=1.0, tip=0.10, warp=0.14;
            if(sv==0){ fat=1.25; tip=0.12; warp=0.16; }
            else if(sv==1){ fat=0.55; tip=0.06; warp=0.08; }
            else if(sv==2){ fat=0.90; tip=0.10; warp=0.12; }
            else if(sv==3){ fat=1.45; tip=0.14; warp=0.18; }
            else if(sv==4){ fat=0.70; tip=0.08; warp=0.10; }
            else if(sv==5){ fat=0.85; tip=0.10; warp=0.15; }
            else if(sv==6){ fat=0.75; tip=0.09; warp=0.08; }
            else if(sv==7){ fat=1.15; tip=0.18; warp=0.16; }
            else if(sv==8){ fat=0.40; tip=0.05; warp=0.06; }
            else { fat=1.55; tip=0.16; warp=0.14; }
            float yN = clamp((pos.y+1.0)*0.5, 0.0, 1.0);
            // 底宽→顶尖 (火焰轮廓), 非上下等宽椭圆
            float rad = lerp(0.62*fat, tip, pow(yN, 0.55));
            float3 np = float3(pos.x/fat*2.1, pos.y*1.55 - tAnim*(2.2+0.8*fTurb), pos.z/fat*2.1) + seedOff*0.05;
            np = domainWarp(np, warp*fTurb);
            float n = fbm3Rot(np)*0.5+0.5;
            float n2 = perlin3D(np*2.6)*0.5+0.5;
            float rXZ = length(float2(pos.x/fat, pos.z/fat));
            float axis = exp(-(rXZ*rXZ)/(max(rad*rad,1e-4)*1.15));
            float edge = 1.0 - smoothstep(rad*0.35, rad*1.05, rXZ);
            float env = axis * edge;
            // 底部柔入 / 顶部尖灭 — 禁止上下平直硬切
            env *= smoothstep(-1.05, -0.55, pos.y) * smoothstep(1.05, 0.15, pos.y);
            // 气态: 强镂空, 保留连通火核
            float gas = lerp(0.05, 1.2, pow(smoothstep(0.22,0.72,n), 1.35)) * lerp(0.45,1.2,n2);
            dens = env * gas;
            // UV 软灭: 远早于面片边界归零
            float uvR = length(float2(p.x*1.35, p.y*0.95));
            dens *= pow(1.0 - smoothstep(0.25, 0.82, uvR), 1.6);
            dens = max(dens, 0.0);
            if(sv==7) dens *= lerp(0.15, 1.0, smoothstep(0.35, 0.75, n2));
            float temp = clamp((0.12+dens*0.85)*(0.55+0.55*(-pos.y+0.15)+0.35*axis)*fHeat, 0.0, 0.90);
            float3 bb = blackbodyApprox(temp);
            if(sv==4) bb=lerp(float3(0.05,0.18,0.85),float3(0.55,0.85,1.0),temp);
            else if(sv==5) bb=lerp(float3(0.04,0.30,0.06),float3(0.40,0.95,0.30),temp);
            else if(sv==6) bb=lerp(float3(0.85,0.30,0.05),float3(1.0,0.95,0.85),temp);
            emit = bb * dens * (2.8+1.2*fInt);
            emit = min(emit, float3(1.25, 0.80, 0.35)*fInt);
            if(vAtlasColor==0) emit = applyUserColor(emit);
            absorb = dens * 0.28;
            albedo = bb;
        } else if(vType==11u){
            // 蒸汽: +100% dens/对比
            float sDens = 1.2 + 2.8 * uTypeVfx[11].x;
            float sSoft = lerp(0.08, 0.28, uTypeVfx[11].y);
            float eCtrl = clamp(uTypeVfx[11].z, 0.0, 1.0);
            float eRate = eCtrl * eCtrl * 0.02;
            float3 np = float3(pos.x*1.7, pos.y*1.5 - tAnim*0.85*eRate, pos.z*1.7) + seedOff*0.035;
            np = domainWarp(np, 0.45*max(eRate*20.0, 0.05));
            float n = fbm3Rot(np)*0.5+0.5;
            float n2 = fbm3Rot(np*1.9+21.0)*0.5+0.5;
            dens = shell * pow(smoothstep(sSoft, 0.78, n), 0.85) * (0.5+0.5*n2) * sDens * 1.6;
            albedo = applyUserColor(float3(0.90,0.92,0.94));
            emit = albedo * dens * 1.35;
            absorb = dens * lerp(0.40, 0.90, uTypeVfx[11].y);
        } else {
            // 烟雾(type12)不走billboard路径(VS已剔除) — 此分支不可达, 保留壳防语法错误
            dens = 0.0;
            emit = float3(0.0,0.0,0.0);
            absorb = 0.0;
        }


        float shadow = 1.0;
        if(dens > 0.002){
            float3 lp = pos;
            float shE = 1.0;
            if(vType==11u || vType==12u){
                float zc = (vType==11u) ? uTypeVfx[11].z : uTypeVfx[12].z;
                zc = clamp(zc, 0.0, 1.0);
                shE = zc * zc * 0.02;
            }
            for(int j=0;j<LSTEPS;j++){
                lp += Ldir * lStep;
                float shShell = 1.0 - length(float3(lp.x*scale.x, lp.y*scale.y, lp.z*scale.z));
                if(shShell <= 0.0) break;
                shShell = clamp(shShell,0.0,1.0);
                float3 snp = domainWarp(float3(lp.x*2.1, lp.y*1.5 - tAnim*1.7*shE, lp.z*2.1)+seedOff*0.04, 0.35);
                float sn = fbm3Rot(snp)*0.5+0.5;
                float sd = shShell * smoothstep(0.18, 0.74, sn);
                shadow *= exp(-sd * lStep * ((vType==10u) ? 1.7 : 2.2));
            }
        }

        float phase = (vType==11u || vType==12u) ? 0.95 : ((vType==10u) ? 0.5 : 0.7);
        float ambient = (vType!=10u) ? 0.22 : 0.22;
        if(vType!=10u){
            emit = albedo * dens * (ambient + shadow * phase);
        } else {
            emit *= (0.5 + 0.6 * shadow);
        }

        float stepAbsorb = absorb * stepLen * 2.9;
        float stepTrans = exp(-stepAbsorb);
        accum += transm * emit * stepLen * ((vType==10u) ? 2.0 : 2.5);
        transm *= stepTrans;
        pos.z -= stepLen;
    }

    float a = (1.0 - transm) * vColor.a * lifeFade;
    if(vType==10u){
        float e = dot(accum, float3(0.299,0.587,0.114));
        a = clamp(e * 0.70 * vColor.a * lifeFade, 0.0, 0.88);
        rgb = min(accum * lifeFade, float3(1.15, 0.75, 0.32));
        // 强制软灭到面片外缘透明
        float er = length(float2(p.x*1.25, p.y*0.9));
        a *= pow(1.0 - smoothstep(0.35, 0.88, er), 1.4);
    } else {
        rgb = accum * lifeFade;
        a = clamp(a, 0.0, 1.0);
    }
    alpha = a;
}

void renderFirework(inout float3 rgb, inout float alpha){
    // 原版: gl_FragColor = vColor * spark; Additive
    float4 tc = sampleAtlas(vUV);
    if(tc.a < 0.08){ alpha = 0.0; return; }
    float3 colUse = applyUserColor(vColor.rgb);
    float phase = vSplash;
    float inten = 1.5;
    if(phase < 0.5) inten = 1.25;
    else if(phase < 1.5) inten = 2.0;            // 头部
    else if(phase > 2.55) inten = 1.7;           // 末期 crackle (phase=2.6)
    else if(phase > 2.45) inten = 1.5;           // 盘龙定制 crackle (phase=2.5, 持续喷不末期)
    else inten = 1.9 * 0.66;                     // 普通拖尾亮度×0.66
    float boom = 1.0 + 0.35 * clamp(uTypeVfx[13].x, 0.0, 1.5);
    // (cond&&cond)?value:1.0 形态触发fxc优化器内部bug(argument pulled into
    // unrelated predicate), 改if/else等价形式 (GL: (phase>1.5&&phase<2.4)?...:1.0)
    float trailBoost;
    if(phase > 1.5 && phase < 2.4)
        trailBoost = 0.85 + 0.45 * clamp(uTypeVfx[13].y, 0.0, 1.5);
    else
        trailBoost = 1.0;
    rgb = colUse * inten * boom * trailBoost * max(tc.rgb, float3(0.55,0.55,0.55));
    alpha = tc.a * max(vColor.a, 0.85);
}


void mainBody(PsoIn i, inout float4 fragColor, inout float4 fragUnder){
    // varying 展开 (等价 GLSL 全局 in)
    vUV = i.vUV; vColor = i.vColor; vTexIdx = i.vTexIdx;
    vLifeRatio = i.vLifeRatio; vGlow = i.vGlow; vFlipScale = i.vFlipScale;
    vBlink = i.vBlink; vSeed = i.vSeed; vSplash = i.vSplash;
    vType = i.vType; vAtlasColor = i.vAtlasColor; vBillRs = i.vBillRs;
    vUnder = i.vUnder; vDust = i.vDust;
    // GL gl_FragCoord.y=底起 vs DX SV_Position.y=顶起 — y翻转成GL等价,
    // fragToImageUv/atmos查表(L97-101)与GL逐位一致(#10108)
    gl_FragCoord = float4(i.pos.x, uScreenSize.y - i.pos.y, i.pos.z, i.pos.w);

    if(vLifeRatio<=0.0) discard;
    float atmosW = atmosCoverage(vType);
    if(atmosW < 0.002) discard;


    if(vType==13u){
        float3 rgb=float3(0,0,0); float a=0.0; renderFirework(rgb, a);
        // (a*=atmosW顺序突变+discard+fragSet的SSA形态触发fxc优化器内部bug
        //  "argument pulled into unrelated predicate"; 改直接乘, 数学等价:
        //  a=tc.a*max(vColor.a,0.85)≥0, atmosW∈[0,1] → a*atmosW与改后a同值)
        if(a * atmosW < 0.004) discard;
        fragSet(float4(rgb * atmosW, a * atmosW)); // additive SRC_ALPHA,ONE
        return;
    }

    // 天气/体积: 纯 GPU 程序化 (雪花改 atlas 双面面片, 不走此支)
    if(vType==7u || vType==9u || vType==10u || vType==11u || vType==12u || vType==14u || vType==15u){
        float3 rgb=float3(0,0,0); float a=0.0;
        if(vType==7u) renderRain(rgb, a);
        else if(vType==14u) renderSplash(rgb, a, uTypeVfx[14].x, uTypeVfx[14].y, uTypeVfx[14].z);
        else if(vType==15u) renderRipple(rgb, a, uTypeVfx[15].x, uTypeVfx[15].y, uTypeVfx[15].z);
        else if(vType==9u) renderLightning(rgb, a);
        else if(vType==10u) renderFire(rgb, a);
        else volumetricRaymarch(rgb, a);
         // (同firework分支: a*=atmosW顺序突变形态触发fxc优化器内部bug,
         //  改直接乘, 数学等价 — a≥0(renderer输出alpha≥0), atmosW∈[0,1])
         // 火焰禁discard — alpha测试在三角形边界处产生选择性丢弃
         // (半透明边缘两侧插值差半像素→一侧discard一侧存活→行/列边界2px锯齿缝);
         // 预乘over下a=0像素rgb×a=0无贡献, discard纯浪费
         if(a * atmosW < 0.004 && vType != 10u) discard;
         // 预乘 over (与蒸汽/烟 mesh 一致); 禁非预乘倾倒亮 rgb
         // (发光体不乘昼夜/天气光照 — #10077 风主: 自发光亮度不随昼夜变暗)
         // [GL对照实锤#2159] GL L931: fragSet(vec4(rgb*a, a)) — rgb必须×a预乘;
         // 原DX漏乘a: 混合(ONE,INV_SRC_ALPHA)下低alpha区(闪电glow/火边缘)亮rgb
         // 全强度倾倒 = 闪电整quad泛蓝底色/火焰边缘泄漏 (勿删×a!)
         fragSet(float4(rgb * a * atmosW, a * atmosW));
         return;
     }

    // 雪花: 翻滚时 pitch 负值翻转 UV, 体现双面面片
    float4 tc = sampleAtlas(vUV);
    float lifeAlpha=smoothstep(0.0,0.1,vLifeRatio);
    float a=tc.a*vColor.a*lifeAlpha*atmosW;
    if(vType==6u){
        // 闪光特效: 轻微提亮 (不改外形)
        float sparkle = clamp(uTypeVfx[6].y, 0.0, 1.5);
        float tw = 0.85 + 0.15 * sin(uTime * (4.0 + 6.0 * sparkle) + vSeed * 0.02);
        a *= lerp(1.0, tw, clamp(sparkle / 1.5, 0.0, 1.0) * 0.55);
    }
    if(a<0.005) discard;
    float3 col;
    if(vGlow>0.0){
        // 火星/萤火虫/烟花: 随机模型必须用贴图色, 禁止 vColor 染色成青蓝
        // 流星(sv8)例外: VS已按粒子种子从合理色板随机取色(vColor),
        //   贴图仅提供alpha形状 — 用vColor实现流星颜色随机+年龄动态
        bool meteorSv8 = (vType==4u && vTexIdx==50);
        // #2240三轮(风主钦定): 火星闪烁增益 = VS按烟花「闪烁半球」随机明灭机制给的
        // 全范围值(无闪烁=1.0) — 火星全部分类含流星/ember一律生效;
        // 昆虫星尘借道粒子保留原 0.88/0.12 微闪(已验收观感, 不吃火星面板)
        float blinkGain = 1.0;
        float blinkMicro = 1.0;
        if(vDust > 0.5) blinkMicro = 0.88 + vBlink * 0.12;
        else if(vType == 4u) blinkGain = vBlink;
        // 三元选swizzle触发fxc优化器内部bug(argument pulled into unrelated
        // predicate), 改if/else等价形式(GL: mcol = meteorSv8 ? vColor.rgb : tc.rgb)
        float3 mcol;
        if(meteorSv8) mcol = vColor.rgb; else mcol = tc.rgb;
        if(vAtlasColor != 0){
            // 真实炭火火星: 程序化色温梯度主体(白热核→饱和主色晕) + 贴图形状余晖
            // (additive LDR下色温梯度是唯一能同时保"亮"与"饱和"的路径:
            //  贴图色×统一增益会R/G同爆→黄白; 分通道色温让外围G/B<1显饱和橙红)
            col = mcol * blinkMicro;                // 贴图原色底(暗部/臂余晖) — 星尘微闪, 火星走blinkGain
            if(!meteorSv8){
                // 流星跳过程序化核/晕: 速度拉伸quad上头部锚定核(圆心v≈0.94,
                // 半径0.06~0.16)上缘超出quad边界被硬切=方头; 流星自有VS色温
                // 动态+贴图白热头核+锥形尾迹的完整设计, 仅提亮即可
                float2 pc = vUV - 0.5;
                float rad2 = dot(pc, pc) * 4.0;      // 0=中心, 1=quad边缘(半径归一平方)
                // 白热核快速过渡(半径12~21%) — 过渡带过宽会让中段G 0.5~1成黄带
                float heatCore = 1.0 - smoothstep(0.015, 0.045, rad2);
                float haloG = exp(-rad2 * 4.0);      // 高斯主色晕(有效半径~50% quad)
                float mx = max(max(mcol.r, mcol.g), mcol.b);
                float3 emberRGB = mcol / max(mx, 1e-3);  // 贴图色相饱和主色(亮度归一)
                float3 body = emberRGB * (0.55 + 0.85 * haloG) * vGlow;
                // #10542(二轮): 核心白热亮度加倍(2.4→4.8) + 不透明实心
                body = lerp(body, float3(1.0, 0.97, 0.88) * 4.8, heatCore * 0.52);
                col = lerp(col, body, 0.85);         // 主体换程序化梯度(贴图色15%保细节)
                col += emberRGB * tc.a * 0.5;        // 贴图形状余晖(星芒/螺旋/十字臂)
                // #10542(二轮): 辉光alpha再加倍透明(0.275→0.1375); 核心不透明(max锚定)
                a = clamp(a + haloG * 0.1375 * vColor.a * lifeAlpha, 0.0, 1.0);
                a = clamp(max(a, heatCore * vColor.a * lifeAlpha), 0.0, 1.0);
            } else {
                col += mcol * vGlow * 1.1;           // 流星: 贴图色温+形态直出提亮
            }
        } else {
            // 自定义色: 形状=alpha, 颜色=用户色 (亮度随 alpha, 禁止满亮铺方块)
            col = tintCol();
            if(vTexIdx == 42 && vDust > 0.5){
                // 星尘粒子(仅星尘标志): 颜色完全=昆虫自定义色, 不冲白不掺白
                // (火星sv0光点同槽42但无标志, 走下方else正常火星自定义色渲染)
                col = tintCol();
                col *= blinkMicro;
                col += tintCol() * vGlow * 0.90;
            } else if(vTexIdx == 165){
                // 主题色重建 — 亮度从贴图提取, 色相从tintCol(vColor hue)重建
                // (tc.rgb直出则hue染色无效, 四变体尾迹全同色)
                // 白核→亮主题色(蓝焰=青白/金焰=亮金), 橙环→饱和主题色
                col = tc.rgb * blinkMicro;
                col = lerp(col, tintCol() * dot(tc.rgb, float3(0.50,0.50,0.50)) * 2.3, 0.65);
                col += col * vGlow * 0.55;
            } else {
                // 核心按密度向白热偏移 (真实火星核心近白; 旧0.30冲白不足显灰暗)
                float coreWhite = clamp(tc.a * 0.50, 0.0, 0.50);
                col = lerp(col, float3(1.0,1.0,1.0), coreWhite);
                col *= blinkMicro;
                col += tintCol() * vGlow * 1.10;
            }
            // 自定义色同标准: 程序化色温梯度(白热核+用户色相饱和晕) + 形状余晖
            float3 tcol = tintCol();
            float tmx = max(max(tcol.r, tcol.g), tcol.b);
            float3 emberU = tcol / max(tmx, 1e-3);
            float2 pcU = vUV - 0.5;
            float rad2U = dot(pcU, pcU) * 4.0;
            float heatU = 1.0 - smoothstep(0.015, 0.045, rad2U);
            float haloU = exp(-rad2U * 4.0);
            float3 bodyU = emberU * (0.55 + 0.85 * haloU) * vGlow;
            // #10542(二轮): 核心白热亮度加倍 + 不透明实心(与贴图色路径对称)
            bodyU = lerp(bodyU, float3(1.0, 0.97, 0.88) * 4.8, heatU * 0.52);
            col = lerp(col, bodyU, 0.85);
            col += emberU * tc.a * 0.5;
            // #10542: 辉光alpha减半(0.55→0.1375); 流星恢复昨天0.55不受调优影响
            float haloMulU = 0.1375;
            if(meteorSv8) haloMulU = 0.55;
            a = clamp(a + haloU * haloMulU * vColor.a * lifeAlpha, 0.0, 1.0);
            // 核心不透明锚定 — 流星豁免(保持昨天形态)
            if(!meteorSv8) a = clamp(max(a, heatU * vColor.a * lifeAlpha), 0.0, 1.0);
        }
        // additive SRC_ALPHA,ONE: 直通色×形状alpha; 贴图边必须已归零
        // (火星/流星尾迹/萤火虫=自发光体, 不乘昼夜/天气光照 — #10077 风主裁决)
        // #2240三轮(风主钦定): 火星闪烁增益作用于整体输出(色+形状alpha), 全部分类含流星/ember
        fragSet(float4(col * blinkGain * atmosW, a * blinkGain));
        return;
    } else {
        if(vAtlasColor != 0){
            col = tc.rgb;
        } else if(vType==1u){
            // 花瓣非随机: 与树叶同强度用自定义色
            float texLum = dot(tc.rgb, float3(0.299, 0.587, 0.114));
            col = tintCol() * (0.25 + texLum * 0.75);
            col = lerp(col, tc.rgb * tintCol() * 2.0, 0.3);
        } else {
            float texLum = dot(tc.rgb, float3(0.299, 0.587, 0.114));
            col = tintCol() * (0.25 + texLum * 0.75);
            col = lerp(col, tc.rgb * tintCol() * 2.0, 0.3);
        }
    }
    fragSet(float4(col*a,a));
}

void PSMain(PsoIn i, out float4 oCol : SV_Target0, out float4 oFish : SV_Target1)
{
    float4 fragColor = float4(0.0, 0.0, 0.0, 0.0);
    float4 fragUnder = float4(0.0, 0.0, 0.0, 0.0);
    mainBody(i, fragColor, fragUnder);
    oCol = fragColor;
    oFish = fragUnder;
}
