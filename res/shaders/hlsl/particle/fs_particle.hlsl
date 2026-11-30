// ============================================================================
// hlsl/particle/fs_particle.hlsl — billboard pass 片元着色器
// (DX11 移植自 glsl/particle/fs_particle.glsl, 逐段忠实转换)
// ============================================================================
// build-bump 2919-28: shader磁盘缓存键=FNV(入口源文本), 改被include文件须改本行才失效重编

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
//       float uLtGlow[3]; float uFieldHumidity;      // reg 9216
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
    float3 uLtGlow;            // 电离光晕色 (#2919原闪电光晕槽 → 流光·电场)
    float  uFieldHumidity;     // 空气湿度0~1 (云覆盖率/云层密度/雨强度合成)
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
    float4 vFieldA : TEXCOORD14;   // (#2919)电场: x=能量 y=活动量s z=boltSeed w=强度S(万伏/米)
    float4 vFieldB : TEXCOORD15;   // (#2919)电场: x=本体球直径px y=亮度vfxD(-1..1) z=电弧剩余s w=画布宽px(rs)
    float4 vFieldC : TEXCOORD16;   // (#2919)电场: yz=伙伴位移px(贯通电弧)
};

// varying 以 static 全局展开 (等价 GLSL 全局 in; 每线程私有, mainBody 入口赋值)
static float2 vUV; static float4 vColor; static int vTexIdx;
static float vLifeRatio; static float vGlow; static float vFlipScale;
static float vBlink; static float vSeed; static float vSplash;
static uint vType; static int vAtlasColor; static float vBillRs;
static float vUnder; static float vDust;
static float4 vFieldA; static float4 vFieldB; static float4 vFieldC;   // (#2919)电场状态/本体直径/伙伴位移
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
        // 流光(type4)强制mip0 — 小quad下自动mip平均稀释发光核心:
        // 128px slot→16px quad (LOD≈3) 白核α1.0被4x4盒平均稀释到<0.4,
        // heatCore/additive能量同塌 = 自发光体暗淡根因;
        // mip0高频星芒在小quad自然采样丢失, 残留核心=亮度完整光点(流光即点状发光体)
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

// ---- 水波: 通透暗环 + 仅脊线刀口高光 ----

// ---- 雨: Niagara 速度拉伸胶囊雨痕 (纯 SDF, 禁止贴图) ----

// ---- 雪晶: 10种程序化风格 (真实4/卡通3/玄幻3) 纯SDF ----
// (snowFold60/snowHexR/snowSoft/snowSeg/snowDendriteArms 统一自
//  glsl/common/snow.glsl)
#include "hlsl/common/snow.hlsl"


// ---- 火焰: 2D 泪滴火舌 (风偏在 VS 顶点剪切; FS 只画直立 UV, 禁空画布逆剪切) ----
// 火焰强度(vfxA)=0 → 几乎无火; sv4烛火/sv5喷枪/sv8喷射火舌特化形态

// ---- 体积火/汽/烟: 纯 FBM 射线步进 (禁止 2D 贴图遮罩) ----



// 类型渲染函数 (#10646 模块化: bb_fns 聚合器内部 type/bb_fn_* 逐个过滤)
#include "hlsl/particle/bb_fns.hlsl"

void mainBody(PsoIn i, inout float4 fragColor, inout float4 fragUnder){
    // varying 展开 (等价 GLSL 全局 in)
    vUV = i.vUV; vColor = i.vColor; vTexIdx = i.vTexIdx;
    vLifeRatio = i.vLifeRatio; vGlow = i.vGlow; vFlipScale = i.vFlipScale;
    vBlink = i.vBlink; vSeed = i.vSeed; vSplash = i.vSplash;
    vType = i.vType; vAtlasColor = i.vAtlasColor; vBillRs = i.vBillRs;
    vUnder = i.vUnder; vDust = i.vDust;
    vFieldA = i.vFieldA; vFieldB = i.vFieldB; vFieldC = i.vFieldC;   // (#2919)电场状态/本体直径/伙伴位移
    // GL gl_FragCoord.y=底起 vs DX SV_Position.y=顶起 — y翻转成GL等价,
    // fragToImageUv/atmos查表(L97-101)与GL逐位一致(#10108)
    gl_FragCoord = float4(i.pos.x, uScreenSize.y - i.pos.y, i.pos.z, i.pos.w);

    if(vLifeRatio<=0.0) discard;
    float atmosW = atmosCoverage(vType);
    if(atmosW < 0.002) discard;

    // 类型分发(#10646 模块化): 函数定义在 type/bb_fn_firework.hlsl
    #include "type/bb_call_firework.hlsl"

    // (#2919) 电场(流光sv7): 本体不显示, quad=影响范围, 只画空气电离放电辉光
    #include "type/bb_call_efield.hlsl"

    // 天气/体积: 纯 GPU 程序化 (雪花改 atlas 双面面片, 不走此支)
    // (#2919)vType==9u(闪电)分支随独立类别删除
    if(vType==7u || vType==10u || vType==11u || vType==12u || vType==14u || vType==15u){
        float3 rgb=float3(0,0,0); float a=0.0;
        // 类型调用片段(#10646 模块化: 调用与函数定义同生共死过滤)
        if(false){}   // else-if 链锚点(全类型过滤时链仍合法)
        #include "type/bb_call_rain.hlsl"
        #include "type/bb_call_splash.hlsl"
        #include "type/bb_call_ripple.hlsl"
        #include "type/bb_call_fire.hlsl"
        #include "type/bb_call_vol.hlsl"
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
    // 流光·点光/阴影粒子不达本PS — pass 2c-1用独立fs_light_spot.hlsl
    // (风主令: 光影PS完全独立实现, 不套用其他变体路径; VS mode4分流)
    float3 col;
    if(vGlow>0.0){
        // 流光/萤火虫/烟花: 随机模型必须用贴图色, 禁止 vColor 染色成青蓝
        // 流星(sv8)例外: VS已按粒子种子从合理色板随机取色(vColor),
        //   贴图仅提供alpha形状 — 用vColor实现流星颜色随机+年龄动态
        bool meteorSv8 = (vType==4u && vTexIdx==50);
        // #2240三轮(风主钦定): 流光闪烁增益 = VS按烟花「闪烁半球」随机明灭机制给的
        // 全范围值(无闪烁=1.0) — 流光全部分类含流星/ember一律生效;
        // 昆虫星尘借道粒子保留原 0.88/0.12 微闪(已验收观感, 不吃流光面板)
        float blinkGain = 1.0;
        float blinkMicro = 1.0;
        if(vDust > 0.5) blinkMicro = 0.88 + vBlink * 0.12;
        else if(vType == 4u) blinkGain = vBlink;
        // 三元选swizzle触发fxc优化器内部bug(argument pulled into unrelated
        // predicate), 改if/else等价形式(GL: mcol = meteorSv8 ? vColor.rgb : tc.rgb)
        float3 mcol;
        if(meteorSv8) mcol = vColor.rgb; else mcol = tc.rgb;
        if(vAtlasColor != 0){
            // 真实炭火余烬: 程序化色温梯度主体(白热核→饱和主色晕) + 贴图形状余晖
            // (additive LDR下色温梯度是唯一能同时保"亮"与"饱和"的路径:
            //  贴图色×统一增益会R/G同爆→黄白; 分通道色温让外围G/B<1显饱和橙红)
            col = mcol * blinkMicro;                // 贴图原色底(暗部/臂余晖) — 星尘微闪, 流光走blinkGain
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
                // (流光sv0光影同槽42但无标志, 走下方else正常流光自定义色渲染)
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
                // 核心按密度向白热偏移 (真实流光核心近白; 旧0.30冲白不足显灰暗)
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
        // 流光亮度滑条(vfxD): 正值=发光强度调制(sv1-9发光变体的"照亮";
        // 标定基准(风主#2416): 0.66=原有效果(×1.0), 默认0.9=×1.36稍亮,
        // 上限1.0=×1.52; clamp 1.5防多层叠加过曝泛白。负值粒子已在VS
        // 分流进点光pass阴影域, 不达此处; 星尘dust=昆虫借道粒子不吃流光
        // 面板, 保持blinkMicro原观感)
        float brightMul = 1.0;
        if(vType == 4u && vDust <= 0.5)
            brightMul = clamp(uTypeVfx[4].w / 0.66, 0.0, 1.5);
        // additive SRC_ALPHA,ONE: 直通色×形状alpha; 贴图边必须已归零
        // (流光/流星尾迹/萤火虫=自发光体, 不乘昼夜/天气光照 — #10077 风主裁决)
        // #2240三轮(风主钦定): 流光闪烁增益作用于整体输出(色+形状alpha), 全部分类含流星/ember
        fragSet(float4(col * blinkGain * atmosW * brightMul, a * blinkGain * brightMul));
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
