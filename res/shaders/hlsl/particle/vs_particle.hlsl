// ============================================================================
// hlsl/particle/vs_particle.hlsl — billboard pass 顶点着色器
// (DX11 移植自 glsl/particle/vs_particle.glsl, 逐段忠实转换)
// ============================================================================
// 绑定 (规范表2A/2C/2D):
//   t0  StructuredBuffer<Pool128> particleData — 粒子池 (GL SSBO binding0;
//        stride128结构化视图, 与CS Particle同布局; DX11 VS 只有 SRV,
//        现行注入代码不写粒子数据, 语义不变)
//   t8  StructuredBuffer<uint>  bbIdx          — compact 后的活粒子索引 (GL binding8)
//   t3  StructuredBuffer<EmitterGPU> emitters  — per-emitter 参数表 (GL binding3)
//   b1  cbuffer ParticleBBVS — 松散 uniform 并入 (见下方 C++ struct)
//   采样器: 本 VS 无纹理采样
// GPU-driven: 无输入装配, SV_VertexID/SV_InstanceID 直读
// ----------------------------------------------------------------------------
// b1 等价 C++ struct (particle_dx11_bindings.h 收录, 布局逐字段一致):
//   struct alignas(16) ParticleBBVSParams {
//       float uTypeVfx[64][4];                       // reg   0..1023
//       float uOceanAlignA[4];                       // reg 1024
//       float uOceanAlignB[4];                       // reg 1025
//       float uOceanAlignC[4];                       // reg 1026
//       float uScreenSize[2], uTime, uFwTrail;       // reg 1027 (xy,z,w)
//       float uEnvWind[2], uEnvWindExt[2];           // reg 1028
//       float uViewAngle, uFireWindFactor;           // reg 1029 (x,y)
//       int   uSkipMeshTypes, uEmitterWindCount;     // reg 1029 (z,w)
//   };
// ============================================================================
// 池t0=结构化SRV(stride128; D3D11禁structured+RAW双misc标志→无RAW字节视图)。
// Pool128与CS Particle(decl_core: 8×float4)同布局; 死代码消除后仅取所需float4分量。
struct Pool128 { float4 f[8]; };
StructuredBuffer<Pool128> particleData : register(t0);
// float流访问器: 全局float下标i → 粒子(i>>5)第((i>>2)&7)个float4的(i&3)分量
float pdF(int i) { return particleData.Load(i >> 5).f[(i >> 2) & 7][i & 3]; }
StructuredBuffer<uint>  bbIdx        : register(t8);
// 全图布料形变场(#2191跟随): 光影点光光心跟随布料晃动(deformOn=0不访问, null安全)
StructuredBuffer<float4> uDeformField : register(t45);
// deformUVOffset内联版(common/deform_warp.hlsl同源 — 粒子域base-only编译
// 管线不走include展开, 故内联): 网格4顶点双线性位移场(图片UV空间)
float2 deformUVOffsetLs(float2 uv, int div) {
    float g = (float)(div - 1);
    float2 f = saturate(uv) * g;
    float2 fl = floor(f);
    float2 fr = f - fl;
    int2 i0 = (int2)clamp(fl, float2(0, 0), float2(g - 1.0, g - 1.0));
    int2 i1 = min(i0 + int2(1, 1), (int2)(g - 1.0));
    float2 r0 = (float2(i0) / g) * 2.0 - 1.0;
    float2 r1 = (float2(i1) / g) * 2.0 - 1.0;
    float2 d00 = (uDeformField[i0.y * div + i0.x].xy - r0) * 0.5;
    float2 d10 = (uDeformField[i0.y * div + i1.x].xy - float2(r1.x, r0.y)) * 0.5;
    float2 d01 = (uDeformField[i1.y * div + i0.x].xy - float2(r0.x, r1.y)) * 0.5;
    float2 d11 = (uDeformField[i1.y * div + i1.x].xy - r1) * 0.5;
    return lerp(lerp(d00, d10, fr.x), lerp(d01, d11, fr.x), fr.y);
}
// #11328 波面信息图(VS采样): 漂浮叶族波峰遮挡判定 (dx11ocean FFT结果图)
Texture2D<float4> uOceanSurfV : register(t44);
SamplerState sVs0 : register(s0);   // linear+clamp (VS SampleLevel用)

// GLSL mod(a,b) → (a - b*floor(a/b)) (fmod 截断语义负数不同, 必须用左式 — 规范§4)
float glMod(float a, float b){ return a - b * floor(a / b); }

// ⚠GL画TRIANGLE_FAN顶点序(BL,BR,TR,TL); DX=TRIANGLESTRIP必须Z字序(BL,BR,TL,TR)
//  — FAN序喂STRIP: (BL,BR,TR)+(TR,BR,TL)共边BR-TR=右对角带双重绘制+左楔形
//  {y>x ∧ x+y<1}空洞 → billboard UV错乱/双重混合模糊/闪电quad画布残缺根因
//  (cull=NONE绕序无关; qu与qo同角一一对应: BL→(0,0) BR→(1,0) TL→(0,1) TR→(1,1))
static const float2 qo[4] = { float2(-0.5,-0.5), float2(0.5,-0.5), float2(-0.5,0.5), float2(0.5,0.5) };
static const float2 qu[4] = { float2(0,0), float2(1,0), float2(0,1), float2(1,1) };
// 火焰细分网格 — 单列×48行=48单元×6顶点=288顶点 (TRIANGLES), 弧线弯曲逐顶点求值→平滑无折角
// gl_VertexID: 0..287=火焰细分网格(仅type10走此分支), 0..3=普通quad(非火焰类型)
// 48行+平滑C²弧+固定宽度轴+弧长UV — 消弯曲处竹节
static const int FIRE_COLS = 1, FIRE_ROWS = 48, FIRE_VERTS = FIRE_COLS * FIRE_ROWS * 6;

cbuffer ParticleBBVS : register(b1) {
    float4 uTypeVfx[64];     // 雪花蓬松→尺寸等 (含type16昆虫; [64]动态类型)
    float4 uOceanAlignA;     // x=enable, y=camH(m), z=k(m/px), w=保留
    float4 uOceanAlignB;     // x=horizonV, y=fovV(rad), z=aspect, w=waveHeight(m)
    float4 uOceanAlignC;     // 粒子域中心px→图片UV仿射: iuv = pos.xy·C.xy + C.zw
    float2 uScreenSize;
    float  uTime;
    float  uFwTrail;         // 烟花曳尾长度 (vfxB)
    float2 uEnvWind;         // 火焰 VS 顶点风偏剪切 (全局兜底: 面板风+微风+声浪)
    float2 uEnvWindExt;      // 全局外部风叠加 (微风+声浪, 与面板风分离)
    float  uViewAngle;       // 0=俯视 … 0.5=平视 … 1=仰视
    float  uFireWindFactor;  // 火焰风感度 0~2 (×0.2折算=旧默认观感, 乘歪斜幅度)
    int    uSkipMeshTypes;
    int    uEmitterWindCount;
    float4 uDeformParams;   // x=deformOn(全图布料形变场), y=deformDiv (#2191跟随)
    float4 uDeformImgRect;  // RT域图片内容矩形归一(x,y,w,h) — 光心warp域换算
    float4 uLightDomain;    // 全屏光照域: xy=全屏尺寸px, zw=图片域→屏幕域仿射
                            // 平移px(#2422: offX=图片中心-屏幕中心, offY=屏幕
                            // 中心行-图片中心行/NDC-y翻转) (#2420 能量RT全屏)
    float4 uLightScale;     // xy=图片域→屏幕域缩放(图片AABB/粒子RT — RT量化/
                            // 降采样拉伸还原), 光照圈贴图片: 拖动/缩放跟随(#2422)
};

// per-emitter 面板风: 粒子 extra.y=emitter索引 → 该emitter的风力×风向
// ⚠ 布局与 uploadEmitterData EmitterGPUData 严格一致 (14×vec4=224B):
// windEnv 是第9个vec4 → 步进224B, 不能当作紧凑vec4数组步进16B!
// velParams.y=vfxB(发光), .z=vfxC(鼠标吸引), .w=vfxA(翅膀频率); lightParams/anisoParams/normalWind=per-emitter
// viewParams: x=视角(per-emitter), y=水面鱼标志, z=水面线y
// 发射器核心结构单一真源(#3113): 布局探针+CPU侧static_assert双侧锁定
#include "hlsl/particle/common/decl_structs.hlsl"
StructuredBuffer<EmitterGPU> emitters : register(t3);

// ── 海洋3D对齐 (#9888): 同 vs_particle_mesh — 类型高度域(对齐海洋世界y)
// billboard全为空中实体 (鱼走mesh pass): 恒水上; 仅水花/涟漪环贴波面上方
float oceanTypeHeightBB(uint type) {
    if (type == 14u || type == 15u) return 0.8;   // 水花/涟漪环
    if (type == 9u) return 8.0;                    // 闪电
    if (type == 13u) return 10.0;                  // 烟花
    return 3.0;                                    // 雨/雪/流光/火等: 低空
}

// VS 输出 (与 fs_particle.hlsl 的 PsoIn 逐字段一致; flat→nointerpolation)
struct PsoOut {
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
    nointerpolation int vAtlasColor : TEXCOORD10;  // 1=随机模型: 用贴图色, 禁止伪青色哨兵
    nointerpolation float vBillRs : TEXCOORD11;    // billboard 半宽(像素), 供闪电 3px 热芯
    float vUnder : TEXCOORD12;     // 海洋水下权重 (#9888): 1=水下(折射层)
    nointerpolation float vDust : TEXCOORD13;   // 1=昆虫星尘子粒子(extra3.x标志)
    float4 vFieldA : TEXCOORD14;   // (#2919)电场: x=能量 y=电离剩余s z=boltSeed w=强度S
    float4 vFieldB : TEXCOORD15;   // (#2919)电场: x=本体球直径px(=size,同sprite全宽域) y=亮度vfxD(-1..1) z=电弧剩余s w=画布宽px(VS rs)
    float4 vFieldC : TEXCOORD16;   // (#2919)电场: yz=伙伴位移px(贯通电弧)
};

// 与 PS 共用 ParticleBBFS 的 RT→图像变换和天空相机快照。
cbuffer ParticleBBFS : register(b2) {
    float2 skyRt : packoffset(c769.x);
    float2 skyCenter : packoffset(c770.z);
    float2 skyDisp : packoffset(c771.x);
    float2 skyCS : packoffset(c771.z);
    int skyMode : packoffset(c772.y);
    int skyLocal : packoffset(c772.z);
    float4 skyCam : packoffset(c789);
    float4 skyWind : packoffset(c790);
    float4 skyFrame : packoffset(c791);
    float4 skyPrev : packoffset(c792);
};

// skImageUVToRay 的逆变换，返回粒子域中心坐标（Y 向上）。
float2 projectMeteor(float3 world){
    float hfov = 2.0 * atan(tan(skyCam.y * 0.5) * skyCam.z);
    float2 uv = float2(0.5 + atan2(world.x,world.z) / hfov,
                       skyCam.x - atan2(world.y,length(world.xz)) / skyCam.y);
    float2 local = (uv - 0.5) * skyDisp;
    float2 px = skyCenter + float2(dot(local,float2(skyCS.x,-skyCS.y)), dot(local,skyCS.yx));
    if(skyLocal == 0) uv = px / skyRt;
    return (uv - 0.5) * float2(uScreenSize.x, -uScreenSize.y);
}

float meteorWakeLimit(float diameter){
    return lerp(0.045, 0.115, smoothstep(2.0, 60.0, diameter)) * uScreenSize.y;
}

float3 typeClassicRGB(uint type){
    if(type==4u) return float3(1.00, 0.28, 0.04); // 流光橙红 (hue18,s0.95,l0.62)
    if(type==5u) return float3(0.55, 0.42, 0.30); // 飞鸟暖棕 (hue30,s0.40,l0.60; 随机模型时由贴图主导)
    if(type==6u) return float3(0.96, 0.97, 0.98); // 雪白
    if(type==7u) return float3(0.90, 0.92, 0.94); // 近无色水
    if(type==8u) return float3(0.93, 0.94, 0.95);
    if(type==9u) return float3(1.00, 0.97, 0.88); // 暖白电
    if(type==10u) return float3(1.00, 0.42, 0.06); // 火橙
    if(type==11u) return float3(0.96, 0.98, 1.00); // 洁白汽 (非脏灰)
    if(type==12u) return float3(0.22, 0.20, 0.18); // 暖灰烟
    if(type==13u) return float3(1.00, 0.82, 0.35); // 烟花 (随机时由 emit 烘焙每发独立色)
    if(type==14u) return float3(0.22, 0.42, 0.58); // 水花青玻璃
    if(type==15u) return float3(0.18, 0.38, 0.54); // 水波青玻璃
    if(type==0u) return float3(0.35, 0.55, 0.12);
    if(type==1u) return float3(0.95, 0.45, 0.55);
    return float3(1.0, 1.0, 1.0);
}

PsoOut VSMain(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
    PsoOut o = (PsoOut)0;   // GLSL 早退路径未赋值的 varying 为未定义; DX 侧零初始化(离屏丢弃, 零视觉影响)
    // GPU-driven: 实例→压缩后的活粒子索引 (compact CS 每帧生成)
    int vi = (int)vid;
    int pi = (int)bbIdx[iid];
    // bitonic排序填充槽哨兵=0xffffffff → 剔除 (防particleData越界读)
    if(pi == int(0xFFFFFFFFu)){
        o.pos=float4(0,-10,1,1);o.vUV=float2(0,0);o.vColor=float4(0,0,0,0);o.vTexIdx=0;o.vLifeRatio=0;o.vGlow=0;o.vFlipScale=1;o.vBlink=1.0;o.vType=99u;o.vAtlasColor=0;o.vBillRs=1.0;o.vUnder=0.0;return o;
    }
    int base=pi*32; // 每粒子32f(8*vec4=128B, 尾部extra2/extra3=扩展自定义状态槽)
    float3 pos=float3(pdF(base+0),pdF(base+1),pdF(base+2));
    // 视角: 绕 X 旋转 Y/Z — 俯视把高度压进景深, 仰视抬升画面高度感
    // per-emitter 视角 — 每个发射器独立(粒子面板视角滑条per-slot),
    // 按粒子归属emitter读取; 无归属(越界)回退uViewAngle(仅特写/benchmark用)
    {
        float vaT = uViewAngle;
        int emIdVa = (int)pdF(base+21);
        if(emIdVa >= 0 && emIdVa < uEmitterWindCount)
            vaT = emitters[emIdVa].viewParams.x;
        float t=clamp(vaT,0.0,1.0);
        float pitchCam=(t<0.5)?lerp(1.10,0.0,t*2.0):lerp(0.0,-0.50,(t-0.5)*2.0);
        float ca=cos(pitchCam), sa=sin(pitchCam);
        float y2=pos.y*ca - pos.z*sa;
        float z2=pos.y*sa + pos.z*ca;
        pos=float3(pos.x, y2, z2);
    }
    float size=pdF(base+3);
    float life=pdF(base+7);
    float roll=pdF(base+8),pitch=pdF(base+9);
    float initLife=pdF(base+10);
    float typeF=pdF(base+16);
    float texIdxF=pdF(base+17);
    float hue=pdF(base+18),lit=pdF(base+19);
    float alpha=pdF(base+20);
    float seed=pdF(base+13);
    o.vSeed=seed;
    o.vSplash=pdF(base+23); // extra.w: rain splash phase
    float vSeed = o.vSeed;
    float vSplash = o.vSplash;

    if(life<=0.0){o.pos=float4(0,-10,1,1);o.vUV=float2(0,0);o.vColor=float4(0,0,0,0);o.vTexIdx=0;o.vLifeRatio=0;o.vGlow=0;o.vFlipScale=1;o.vBlink=1.0;o.vType=99u;o.vAtlasColor=0;o.vBillRs=1.0;return o;}
    uint type=(uint)typeF;
    o.vType=type;
    o.vAtlasColor=0;
    // 烟花零尺寸: 不画
    if(type==13u && size < 0.5){
        o.pos=float4(0,-10,1,1);o.vUV=float2(0,0);o.vColor=float4(0,0,0,0);o.vTexIdx=0;o.vLifeRatio=0;o.vGlow=0;o.vFlipScale=1;o.vBlink=1.0;o.vBillRs=1.0;return o;
    }
    // 禁止billboard: 叶/瓣/纸 + 飞鸟 + 鱼群6(mesh) + 体积天气 + 昆虫(mesh路径); 闪电9/火焰10 走专属路径
    if(type<=3u || type==5u || type==6u || (type>=7u && type<=12u && type!=9u && type!=10u) || type==14u || type==15u || type==16u){
        o.pos=float4(0,-10,1,1);o.vUV=float2(0,0);o.vColor=float4(0,0,0,0);o.vTexIdx=0;o.vLifeRatio=0;o.vGlow=0;o.vFlipScale=1;o.vBlink=1.0;o.vBillRs=1.0;return o;
    }
    // 流光点光/阴影域(t4, 非昆虫星尘): uSkipMeshTypes==4专属pass。
    // 光影(sv0,texIdx42)=点光照亮; 负亮度(emitShift.z=vfxD<0)时全部流光
    // 变体进阴影域(乘法遮暗); 其余变体正亮度保持additive发光(亮度调制强度)。
    // 星尘(texIdx42+extra3.x标志)与炽热余烬(165)不属此域, 仍走additive。
    // 能量标度sN: 同位置N粒子over叠加会瞬时饱和(E=1-Π(1-e))把场景项
    // 压零=死色圆盘; 分摊e×1.25/max(N,1.25)使中心E≈|b|(光通量守恒,
    // 单粒子域N≤1.25时全能量) — 山树纹理在中等亮度下保留。
    bool sparkDom = (type==4u && texIdxF>=42.0 && texIdxF<=51.0
                     && texIdxF != 49.0          // (#2919)sv7电场quad=影响范围, 不入点光/阴影域
                     && pdF(base+28) <= 0.5);
    float sN = 1.0;
    bool lightSpot = false;
    bool topSpark = false;
    float meteorRate = 1.0;
    if(sparkDom){
        int emIdL=(int)pdF(base+21);
        float vfxDL = 0.5;  // 无归属emitter回退默认亮度
        float nEm = 1.25;
        float epm = 0.0;    // 出生位置模式
        if(emIdL>=0 && emIdL<uEmitterWindCount){
            vfxDL = emitters[emIdL].emitShift.z;
            nEm = emitters[emIdL].velParams.x;
            epm = emitters[emIdL].emitShift.w;
            topSpark = abs(epm - 1.0) < 0.5;
            meteorRate = clamp(emitters[emIdL].emitParams.w, 0.0, 5.0);
            if(meteorRate < 0.1) meteorRate = 0.0;
        }
        lightSpot = (vfxDL < 0.0) || (texIdxF == 42.0);
        // 能量标度: 固定位置模式(4)=N粒子同位重叠, 分摊e×1.6/N使中心
        // E≈1.2|b|(光通量守恒, 不分摊则瞬时饱和=死色圆盘); 其余模式(全图
        // /随机/顶部…)=粒子分散, 每粒子=独立光源全能量(分摊会把分散的
        // 光影摊成不可见 — 随机变体只见亮片不见光照的根因)
        sN = (epm > 3.5) ? (1.6 / max(nEm, 1.25)) : 1.0;
    }
    bool meteor = type == 4u && (int)texIdxF == 50 && !lightSpot;
    if(uSkipMeshTypes==4){
        if(!lightSpot){
            o.pos=float4(0,-10,1,1);o.vUV=float2(0,0);o.vColor=float4(0,0,0,0);o.vTexIdx=0;o.vLifeRatio=0;o.vGlow=0;o.vFlipScale=1;o.vBlink=1.0;o.vType=99u;o.vAtlasColor=0;o.vBillRs=1.0;return o;
        }
    } else {
    // additive 仅流光(星尘/余烬)/烟花; 闪电/烟花走预乘 (禁 additive 激光/铁丝过曝)
    // 昆虫(type=16)/飞鸟(type=5)走mesh路径, 不渲染billboard (含Pass 2b additive)
    // 流星在预乘通道写入纯发光 RGB，不累加遮挡 alpha。
    bool additive = (type == 4u || type == 13u) && !lightSpot && !meteor;
    if(uSkipMeshTypes==2 && !additive){
        o.pos=float4(0,-10,1,1);o.vUV=float2(0,0);o.vColor=float4(0,0,0,0);o.vTexIdx=0;o.vLifeRatio=0;o.vGlow=0;o.vFlipScale=1;o.vBlink=1.0;o.vType=99u;o.vAtlasColor=0;o.vBillRs=1.0;return o;
    }
    if(uSkipMeshTypes!=2 && !meteor && (type==4u||type==5u||type==6u||type==13u||type==16u)){
        o.pos=float4(0,-10,1,1);o.vUV=float2(0,0);o.vColor=float4(0,0,0,0);o.vTexIdx=0;o.vLifeRatio=0;o.vGlow=0;o.vFlipScale=1;o.vBlink=1.0;o.vType=99u;o.vAtlasColor=0;o.vBillRs=1.0;return o;
    }
    // 火焰细分网格pass (uSkipMeshTypes==3, TRIANGLES 72顶点): 只画type10;
    // 其他pass (mode 0/1/2/4, FAN 4顶点) 禁画火焰 — 弧线弯曲在4顶点间线性插值会折角
    if(uSkipMeshTypes==3 && type!=10u){
        o.pos=float4(0,-10,1,1);o.vUV=float2(0,0);o.vColor=float4(0,0,0,0);o.vTexIdx=0;o.vLifeRatio=0;o.vGlow=0;o.vFlipScale=1;o.vBlink=1.0;o.vType=99u;o.vAtlasColor=0;o.vBillRs=1.0;return o;
    }
    if(uSkipMeshTypes!=3 && type==10u){ // [对照2] mode3禁用时mode1仍画火焰
        o.pos=float4(0,-10,1,1);o.vUV=float2(0,0);o.vColor=float4(0,0,0,0);o.vTexIdx=0;o.vLifeRatio=0;o.vGlow=0;o.vFlipScale=1;o.vBlink=1.0;o.vType=99u;o.vAtlasColor=0;o.vBillRs=1.0;return o;
    }
    }
    // 火焰(10)/闪电(9)的hue/lit/alpha实时读emitter表(与vs_particle_mesh
    // 同源, uploadEmitterData每帧上传) — 出生快照仅作无归属emitter
    // 回退; 取消勾选自定义色(colorHue=-1)时存量粒子同帧回本色/默认透明。
    // 流光(4)/烟花(13)禁用: 子粒子派生色(cs_physics流星尾迹/陨石碎片按父hue
    // 派生, 烟花每发烘焙色+crackle)语义, 实时覆盖会破坏; 且寿命短自然恢复。
    if(type==9u||type==10u){
        int emIdC=(int)pdF(base+21);
        if(emIdC>=0 && emIdC<uEmitterWindCount){
            float hueEm=emitters[emIdC].typeParams.z;
            hue=hueEm;
            if(hueEm>=0.0) lit=emitters[emIdC].typeParams.w;
            alpha=emitters[emIdC].sizeDir.w;
        }
    }
    float depthF=1.0+pos.z*0.001;
    float screenScale = uScreenSize.y / 1080.0;
    float rs=max(size,2.0)*depthF*screenScale;
    float rsBaseF=rs;   // (#2919)电场: 伙伴展开前的本域画布半宽(未跨伙伴扩幅的基准)
    float partnerS=0.0; // (#14904)贯通伙伴电场强度(万伏/米) → FS按双方强度和定主线数
    float fieldBlink=0.0;   // (#14899)电场: 闪烁频率Hz(emitters.velParams.w)→FS事件序列
    float fieldBright=0.9;  // (#14899)电场: 面板亮度(emitters.vfxD=emitShift.z)→FS发光亮度
    // 流光视觉放大2.0x — 真实炭火余烬=小而醒目的自发光体; 旧8px基准在
    // screenScale<1(小图RT)时quad仅~5px, 白热核+光晕不足1-2px=暗淡小点
    // (且FXAA边缘滤波会抹掉<2px的白热点, 放大使白核≥3px实心抗抹)
    // 星尘(42)随后覆写rs不受影响; 流星(50)头部在2.0x上再×1.15更醒目
    if(type==4u) rs *= 2.0;
    // 彩虹锁定变体衬景粒(出生端cs_emit_spark psize=0): 零尺寸纯FS弧 —
    // 豁免267行2px下限防小光点残留(风主令"删除光斑"); 随机域sv9光斑不受影响
    if(type==4u && size < 0.01) rs = 0.0;
    // (#2919) sv7电场: quad=电离辉光画布。尺度与"影响半径"分离 —
    // 影响半径(extra3.z面板设定/0=按强度自动)是CS贯通放电的可达域(世界px,
    // 可远超画面), 画布若直用它会把分形通道推到画面外(天空scope实测消失)。
    // 画布半径: 用户半径>0则用之(钳到视半对角); 否则按强度占满量程比例×
    // 视半对角(0.12~0.45 → 微弱场短弧, 强场长弧); 有伙伴电弧时展开覆盖伙伴。
    // 不经screenScale(世界px≡NDC换算域, 同lightSpot);
    // 粒子本体「大小」仅供物理/碰撞, 默认不显示sprite。
    if(type==4u && (int)texIdxF == 49){
        float viewHalf = 0.5 * length(uScreenSize.xy);
        float rp = pdF(base + 30);                       // 面板影响半径px(出生快照)
        float sv = abs(pdF(base + 27));                  // 电场强度万伏/米
        // 画布按**物理过电压比**(sv/900 = k/3, k=|S|/击穿场强300)取尺度 — 与面板量程
        // (±5000, #14904)无关, 天气闪电(强度百级)与原设计长度一致
        float rsF = rp > 1.0 ? min(rp, viewHalf)
                             : viewHalf * clamp(0.12 + 0.30 * (sv / 900.0), 0.12, 0.45);
        rsBaseF = rsF;                                   // 伙伴展开前的本域画布(球壳基准)
        float pn = pdF(base + 28);                       // 伙伴idx+1(贯通电弧须覆盖伙伴位移)
        if(pn > 0.5){
            int pbR = ((int)pn - 1) * 32;
            // ×2.2: 画布p空间↔屏幕为半幅(p=vUV*2-1, quad角点±0.5) ⇒ 要覆盖距离dist的
            // 伙伴并留出蜿蜒余量, rs须≥2.2*dist(#14956实测贯通线被画布边界裁短)
            rsF = max(rsF, length(float2(pdF(pbR + 0), pdF(pbR + 1)) - pos.xy) * 2.2);
            partnerS = pdF(pbR + 27);                    // 伙伴强度(贯通主线数按双方强度和)
        }
        // (#14979)上限1.8→2.6: 异性电极间距大时 rsF=2.2*dist 被旧上限截掉 → 通道冲出画布被
        // quad直边平截成"直角方头"; 离屏 fragment 被视口剔除, 抬上限不增每像素成本。
        rs = clamp(rsF, 2.0, viewHalf * 2.6);
        // (#14862)本体=全透明球状结构: 透明度实时读发射器(面板「自定义颜色」
        // alpha改存量粒子同帧生效; 默认0=完全不可见), 与火焰/光影槽同款套路
        int emIdFd = (int)pdF(base + 21);
        if(emIdFd >= 0 && emIdFd < uEmitterWindCount){
            alpha = emitters[emIdFd].sizeDir.w;   // (#14862)本体透明度=自定义颜色alpha实时
            // (#14904风主令)自定义颜色**RGB也须实时**: 旧只alpha实时, hue/lit存出生
            // 快照 → 面板改色要等粒子重生才变(实测改色相后存量球仍是旧色)。
            // 与火焰(10)/光影(sv0)同款: typeParams.z<0 = 随机模型/贴图本色
            float4 tpF = emitters[emIdFd].typeParams;
            if(tpF.z >= 0.0){ hue = tpF.z; lit = tpF.w; } else hue = -1.0;
            // (#14901)「大小」实时跟面板: 粒子存的是出生快照, 面板改值对存量粒子
            // 毫无效果(旧症状"大小参数毫无效果"); 与sv0光照半径同款实时读表套路
            float szEm = emitters[emIdFd].lifeParams.z;
            if(szEm > 0.5) size = szEm;
            fieldBlink = emitters[emIdFd].velParams.w;    // (#14899)闪烁频率→FS
            fieldBright = emitters[emIdFd].emitShift.z;   // (#14899)亮度vfxD→FS
        }
    }
    // 光影(sv0点光)光照半径实时跟随emitter「大小」(sizeOverride=
    // lifeParams.z): 无限寿命粒子永不重生, 出生size快照会让面板/
    // 半径滑条调光照范围失效 — 实时读emitter表(火焰hue/lit同款套路)
    if(lightSpot){
        int emIdR=(int)pdF(base+21);
        if(emIdR>=0 && emIdR<uEmitterWindCount){
            float szRt = emitters[emIdR].lifeParams.z;
            // 光照quad半径=0.5×rs=2×szRt=发射半径er(世界px, pos域与RT 1:1) —
            // 勿乘screenScale: er=emitRadius×scope已是绝对世界像素,
            // 乘它会把半径缩到RT高/1080倍(范围偏小根因)
            if(szRt > 0.5) rs = max(szRt * 4.0, 8.0) * depthF;
            // 光色/透明度实时跟随emitter(火焰hue/lit同款): 无限寿命粒子
            // 永不重生, 出生色快照会让面板改自定义色不实时生效
            float4 tpC = emitters[emIdR].typeParams;
            if(tpC.z >= 0.0){ hue = tpC.z; lit = tpC.w; }
            else hue = -1.0;
            alpha = emitters[emIdR].sizeDir.w;
        }
        // 光心跟随全图布料晃动(#2191同源deformWarpUV): 光照quad顶点整体
        // 位移 — 光照"贴"在图片内容上随布料扭动(否则独立圆圈脱节)
        // pos.xy=屏幕像素域(中心原点,y向上) — 先转RT归一域(角点原点,
        // y向下0=顶); uDeformImgRect=图片内容矩形归一(y顶基准; #2422修复:
        // 旧直传像素值与rN归一域错乱→iuvR≈(0,1)恒采样左下角自由顶点布料
        // 位移=光照圈抖动剧烈且与布料不对齐)
        if(uDeformParams.x > 0.5 && uDeformImgRect.z > 0.001){
            float2 rN = float2(pos.x / uScreenSize.x + 0.5,
                               0.5 - pos.y / uScreenSize.y);
            float2 iuvR = (rN - uDeformImgRect.xy) / uDeformImgRect.zw;
            // 粒子pos=刚性位置 → iuvR=光心贴附UV精确值(无需不动点迭代;
            // ps_sky像素含布料位移才需迭代反查 — 两用途差异)
            // display=u+dUV(u): 光心贴布料内容位移方向为正
            // (deformUVOffsetLs返回图片UV域位移, ps_sky#2191同源)
            float2 dUV = deformUVOffsetLs(iuvR, (int)uDeformParams.y);
            // 出图边缘淡出: 布料场仅图内有效, deformUVOffsetLs内部saturate
            // 钳边延续边界位移; 图外0.25UV带线性衰减到0 — 光心跨界平滑
            // (旧硬门控iuvR∈[0,1]边界处跳0↔边界大位移=可见抖动)
            float2 cc = abs(iuvR - 0.5);
            dUV *= saturate((0.75 - max(cc.x, cc.y)) * 8.0);
            float2 dRt = dUV * uDeformImgRect.zw;   // δ回RT归一域
            pos.x += dRt.x * uScreenSize.x;
            pos.y -= dRt.y * uScreenSize.y;          // RT y向下→pos y向上
        }
    }
    // 星尘粒子(texIdx=42+extra3.x标志): 随z变化大小 (近=9px, 远=5px)
    // extra3.x标志区分: 流光sv0光影也用slot42 — 无标志走正常流光渲染
    // (#2240: 旧无条件特判把流光光影也压成2.5~4.5px微点=不可见)
    o.vDust = 0.0;
    if(type==4u && (int)texIdxF==42 && pdF(base+28) > 0.5){
        float zNorm = clamp(pos.z * 0.001 + 0.5, 0.0, 1.0);
        rs = lerp(2.5, 4.5, zNorm);
        o.vDust = 1.0;
    }
    // 火焰: 固定画布倍率; 风偏改 VS 顶点剪切 (禁放大空画布→竖直面片/裁切乱模)
    // 生长因子 — 声明于函数作用域供 t10 块使用 (以根锚为不动点缩放)
    float grow = 1.0;
    if(type==10u){
        rs *= 2.4;
        // 生长=从小变大, 固定 0.3s, 与寿命解绑 (无限寿/短寿同一时钟)
        // grow不乘rs — 在t10块内以根锚(0,-0.5)为不动点缩放rot
        // (#3443) uLightScale.z=1(静态档): 跳过出生淡入ramp, 火焰直接满尺寸显示
        float ageAbs = max(initLife - life, 0.0);
        grow = (uLightScale.z > 0.5) ? 1.0
             : lerp(0.15, 1.0, smoothstep(0.0, 0.3, ageAbs));
    }
    if(type==11u||type==12u) rs *= 2.35;
    // 闪电段: 可见粗细 (大小由 CS boltScale 决定)
    if(type==9u) rs *= 1.05;
    if(type==8u) rs *= 1.55;
    if(type==7u && vSplash > 0.5) rs *= 2.4;
    if(type==14u) rs *= 0.69;
    if(type==15u) rs *= 2.6;
    float flipSY=max(abs(cos(pitch)),0.05);
    // (#2919 #14956) sv7电场画布必须是屏幕轴对齐正方形: 粒子pitch会把画布纵向压扁
    // cos(pitch)(实测≈0.45), 使正负贯通线长度只剩电极间距的一半(天气闪电"太短/看不见")。
    // roll的旋转在 vFieldC 处已反向补偿, 画布本身不受 roll/pitch 影响。
    if(type==4u && (int)texIdxF == 49) flipSY = 1.0;
    float flipS=cos(pitch);
    // 火焰细分网格顶点反解 — 必须 type==10u 且 vid<FIRE_VERTS
    // (非火焰类型粒子 vid=0..3, 禁误入网格分支)
    float2 off; float2 uvq;
    if(type==10u && vid < (uint)FIRE_VERTS){
        int vidF = (int)vid;
        int cell = vidF / 6;                 // 0..47
        int tri  = vidF % 6;                 // 0..5
        // 单元内角点(u,v): t0=(0,0) t1=(1,0) t2=(0,1) t3=(0,1) t4=(1,0) t5=(1,1)
        // ⚠ t4=(1,0)! v按行: t2/t3/t5在v=1行, t0/t1/t4在v=0行
        int u = (tri==1||tri==4||tri==5) ? 1 : 0;
        int v = (tri==2||tri==3||tri==5) ? 1 : 0;
        // 网格边界禁重叠 — 相邻三角形共享边由GL填充规则保证不重不漏;
        // 大pad重叠会让同一像素被uv错位的两个三角形叠加(q.x差~0.5)→单元格边界密度/边缘突变=三角形像素风
        // 单列×12行 — 消除列边界(火焰宽度沿法线直线, 水平无弯曲, 列细分多余;
        // 4列共享边在sway+uvEdge下产生2px锯齿缝 → 单列仅保留行边界=弧线细分)
        // ⚠ 单列时cell必须直接映射行(cy=cell, cx=0), 禁用4列的cell%4/cell/4分解
        // 正确角点表后共享边顶点精确相同, GL fill rule保证无缝 → pad=0
        // (禁pad>0: 重叠区uv错位→单元格边界密度突变=拼块感)
        int colsUse = FIRE_COLS;
        int cx = (colsUse == 1) ? 0 : (cell % FIRE_COLS);
        int cy = (colsUse == 1) ? cell : (cell / FIRE_COLS);
        if(cy >= FIRE_ROWS){
            o.pos=float4(0,-10,1,1);o.vUV=float2(0,0);o.vColor=float4(0,0,0,0);o.vTexIdx=0;o.vLifeRatio=0;o.vGlow=0;o.vFlipScale=1;o.vBlink=1.0;o.vBillRs=1.0;return o;
        }
        float gx = float(cx+u) / float(FIRE_COLS);
        float gy = float(cy+v) / float(FIRE_ROWS);
        float px = gx;
        float py = gy;
        off = float2(px * 2.0 - 1.0, py * 2.0 - 1.0) * 0.5; // qo域[-0.5,0.5]
        uvq = float2(gx, gy);
    } else {
        off = qo[vi];
        uvq = qu[vi];
    }
    float meteorSpeed = 0.0;
    float wakeSec = 0.0;
    if(meteor){
        meteorSpeed = length(float2(pdF(base+4), pdF(base+5)));
        float margin = 3.2 * max(size, 2.0);
        float maxLength = meteorWakeLimit(size);
        float projectedSpeed = meteorSpeed * 0.2 * depthF * screenScale;
        wakeSec = min(pdF(base+23), maxLength / max(1.0, projectedSpeed));
        float train = meteorSpeed * min(initLife - life, wakeSec);
        off = float2(off.x * 2.0 * margin, lerp(-margin - train, margin, off.y + 0.5));
        uvq = off;  // 头心为原点，+Y 为飞行方向，单位为场景像素
        rs = size < 0.01 ? 0.0 : 0.2 * depthF * screenScale;
        flipSY = 1.0;
    }
    float c=cos(roll),s=sin(roll);
    float2 rot=float2(off.x*c-off.y*s,off.x*s+off.y*c);
    // 雨滴: 沿速度方向拉长 (UE Niagara 式 streak)
    if(type==7u && vSplash < 0.5){
        float2 vel2 = float2(pdF(base+4), pdF(base+5));
        float vlen = length(vel2);
        if(vlen > 1.0){
            float2 dir = vel2 / vlen;
            float2 perp = float2(-dir.y, dir.x);
            float streak = 2.2 + 3.5 * clamp(vlen / 200.0, 0.0, 1.0);
            rot = off.x * perp * 0.62 + off.y * dir * streak * 0.5;
        }
    }
    if(type==13u){
        // size 驱动点径; 头部(flair)再 ×1.5
        float phase = vSplash;
        flipSY = 1.0;
        rot = float2(off.x, off.y);
        float mul = 0.22;
        // 所有烟花主粒子(爆星)大小×1.5 — VS渲染端纯视觉缩放,
        // 禁改CS端size(decay减法/size<=0死亡判定会连带拉长爆星寿命改变时序)
        const float kMainMul = 1.2;
        float cap = 63.0;
        bool isMain = false;
        if(phase < 0.5) mul = 0.24 * 0.6;       // shell 主体×0.6
        else if(phase < 1.5){
            mul = 0.30 * 0.6 * kMainMul;        // flair 主粒子(爆星)×1.5
            isMain = true;
        }
        else if(phase > 2.4){
            // crackle (含末期 2.6 和盘龙定制 2.5)
            // 满天星(seedT=4, angVel.w): 爆星恒隐形(size=0.25), 可见主体=末期
            // crackle星海 → 视为其主粒子同×1.5; 其余模型crackle=余烬次级不变
            mul = 0.28;
            if(abs(pdF(base+15) - 4.0) < 0.25){
                mul *= kMainMul;
                isMain = true;
            }
        }
        else {
            // 普通拖尾×0.5; 曳尾滑条仍影响点径
            float tw = clamp(uFwTrail, 0.0, 1.5);
            mul = 0.28 * (0.70 + tw * 0.55) * 0.5;
        }
        // 主粒子上限同步×1.5: 大烟花爆星(bombSize>233@1080p)原本已顶格63px,
        // 不抬上限则×1.5被钳制失效; 壳弹/拖尾/余烬crackle仍受63px上限
        if(isMain) cap = 63.0 * kMainMul;
        float szMin = (phase > 1.5 && phase < 2.4) ? 2.5 : 2.5;
        float szPx = max(size * mul * screenScale, szMin);
        rs = clamp(szPx, szMin, cap);
    }
    if(type==9u){
        // 正方形画布: 电弧外形 100% 由 FS SDF 决定, 禁拉成长条面片拼接
        rot = float2(off.x, off.y);
        flipSY = 1.0;
        rs *= 3.2; // 正方形画布容纳整弧, 外形纯 FS
    }
    if(type==10u){
        rot = float2(off.x, off.y);
        flipSY = 1.0;
        vSplash = -2.0;
        int fsv = (int)clamp(texIdxF - 101.5, 0.0, 9.0);
        bool isJet = (fsv == 5 || fsv == 8);
        float fAx = clamp(uTypeVfx[10].x / 0.9, 0.0, 1.67);
        // #14817 火焰emitter实时参数单点读取(hue/lit/alpha同款套路, 每帧
        // uploadEmitterData): 无限寿命火焰永不重生, 出生快照会让滑条/十字
        // 交互改参数对存量粒子失效
        float jetTheta = pdF(base+15);
        int emIdF = (int)pdF(base+21);
        if(emIdF >= 0 && emIdF < uEmitterWindCount){
            // 喷射方向实时: emitParams.w=面板vfxE(十字右键旋转/滑条) —
            // 出生快照(angVel.w)仅作无归属emitter回退; <=-0.5=未初始化→0(上)
            float wJ = emitters[emIdF].emitParams.w;
            if(wJ > -0.5) jetTheta = radians(clamp(wJ, 0.0, 360.0));
            // 大小实时: lifeParams.z=面板「大小」滑条(滚轮/滑条, sizeOverride
            // 实时上传) — 重算出生链(×fsz变体系数×强度坍缩, 与cs_emit_fire
            // 同源双表); 光影点光sizeOverride同款(无限寿命不重生)
            float szRtF = emitters[emIdF].lifeParams.z;
            if(szRtF > 0.5){
                static const float fszVs[10] = {1.35,0.55,0.95,1.55,0.70,0.85,0.80,1.10,0.42,1.70};
                float szLiveF = szRtF * fszVs[fsv]
                              * (0.15 + 0.85 * pow(fAx, 1.2));
                rs = max(szLiveF, 2.0) * depthF * screenScale * 2.4;
            }
        }
        bool jetBend = abs(jetTheta) > 0.001;
        float jetLen = 1.0;
        if(fsv == 8)
            jetLen = (1.5 + 2.2*fAx) * (0.35 + 0.65*fAx);
        else if(fsv == 5 || jetBend)
            jetLen = 1.8 + 2.8*fAx;
        float straightK = 1.0 / max(1.0 - smoothstep(0.90, 1.00, clamp(uTypeVfx[10].x, 0.0, 1.5)), 0.02);
        float L = jetLen * (fsv == 8
            ? lerp(0.15, 0.95, clamp(fAx, 0.0, 1.0))
            : lerp(0.55, 1.0, clamp(fAx, 0.0, 1.0))) * straightK;
        if(isJet || jetBend){
            float yA = clamp(off.y + 0.5, 0.0, 1.0);
            off = float2(off.x, -0.5 + yA * jetLen);
            rot = float2(off.x, off.y);
        }
        float arcH = clamp(off.y + 0.5, 0.0, jetLen);
        float alongU = clamp(arcH / max(jetLen, 1e-4), 0.0, 1.0);

        int emId = (int)pdF(base+21);
        float2 emWind = uEnvWind - uEnvWindExt;
        float windTurb = 0.0;
        if(emId >= 0 && emId < uEmitterWindCount){
            emWind = emitters[emId].windEnv.xy;
            windTurb = max(emitters[emId].windEnv.z, 0.0);
        }
        float2 leanWind = emWind + uEnvWindExt;
        // #2902风主令: 风感度0~2线性; ×0.2折算=wf1.0对应旧默认0.2观感
        float leanK = 0.48 * clamp(uFireWindFactor, 0.0, 2.0);
        // 环境湍流滑条 0~2 → 吹歪 1×~2× (只放大已受风的焰段)
        float wt = clamp(windTurb * 0.5, 0.0, 1.0);
        leanK *= lerp(1.0, 2.0, wt);
        float2 up = float2(0.0, 1.0);

        // 沿弧错相: 各高度相位不同 → 焰气碎动, 不是整根同相摇杆
        float nT = 0.0;
        if(wt > 1e-4){
            float ph = alongU * (8.0 + 8.0 * wt) + pdF(base+13) * 0.017;
            float spd = 1.6 + 2.8 * wt;
            nT = sin(ph + uTime * spd) + 0.50 * sin(ph * 1.83 - uTime * spd * 1.31 + 0.9);
        }

        if(jetBend){
            float2 jetVec = float2(sin(jetTheta), cos(jetTheta));
            // C² 抬升中心线; 宽度必须垂直切线(焰带贴弧), 禁 N0→N1 插值 — 那是纸片翻折
            float tL = clamp(arcH / max(L, 1e-4), 0.0, 1.0);
            float dB, B;
            if(arcH <= L){
                dB = tL*tL*tL*(tL*(tL*6.0-15.0)+10.0);
                B  = L * (tL*tL*tL*tL*(tL*(tL-3.0)+2.5));
            } else {
                dB = 1.0;
                B  = 0.5 * L + (arcH - L);
            }
            float2 P  = float2(0.0, -0.5) + jetVec * arcH + (up - jetVec) * B;
            float2 dP = jetVec + (up - jetVec) * dB;
            float tl = length(dP);
            float2 T = (tl > 1e-5) ? dP / tl : up;
            float2 N = float2(-T.y, T.x);
            float s1 = (arcH <= L) ? (30.0 * tL * tL * (tL - 1.0) * (tL - 1.0)) : 0.0;
            float kappa = length(up - jetVec) * s1 / max(L * tl * tl, 1e-4);
            float wMul = clamp(1.0 / (1.0 + kappa * 0.16), 0.82, 1.0);
            float W = alongU * alongU;
            if(isJet){
                W *= dB * dB;
                W *= smoothstep(0.18, 0.55, alongU);
            }
            float windX = (leanWind.x / 16.0) * leanK * W;
            if(isJet)
                windX += W * wt * 0.09 * nT;
            P.x += windX;
            rot = P + N * off.x * wMul;
            uvq.y = alongU;
            vSplash = alongU;
        } else {
            float W = alongU * alongU;
            if(isJet)
                W *= smoothstep(0.28, 0.70, alongU);
            float windX = (leanWind.x / 16.0) * leanK * W;
            if(isJet)
                windX += W * wt * 0.09 * nT;
            rot.x += windX;
        }
        float lifeR = life / max(initLife, 0.001);
        float deathK = 1.0;
        if((fsv == 4 || fsv == 5) && initLife < 1e4)
            deathK = clamp(lifeR / 0.25, 0.06, 1.0);
        rot = float2(0.0, -0.5) + (rot - float2(0.0, -0.5)) * grow * deathK;
        // #14817 基底严格对准发射位置: 固定位置(mode4)+半径0=精确点发射
        // (CPU Box0哨兵) → 画布上移半幅(底=粒子pos=发射位置x,y); grow/
        // 喷射旋转不动点=根锚(0,-0.5), 平移后=发射点 → 火焰绕发射位置
        // 旋转 ✓. 其余模式画布中心=pos保持旧行为(限定影响面).
        if(emIdF >= 0 && emIdF < uEmitterWindCount
           && emitters[emIdF].emitShift.w > 3.5
           && abs(emitters[emIdF].sizeDir.x) < 0.5
           && abs(emitters[emIdF].sizeDir.y) < 0.5)
            rot.y += 0.5;
    }
    float2 po=rot*float2(rs,rs*flipSY);
    float2 ndc=(pos.xy+po)/(uScreenSize*0.5);
    float depthNDC=clamp(pos.z*0.0005,0.0,0.99);
    // GL: gl_Position.z=depthNDC*2-1 (NDC[-1,1], 窗口深度=(z+1)/2=depthNDC)
    // D3D: NDC z∈[0,1]直映射窗口深度 → o.pos.z=depthNDC 即与GL窗口深度
    // 逐位一致(附录A裁定#11; 原样照搬*2-1会使z<0被近平面裁掉)
    o.pos=float4(ndc.x,ndc.y,depthNDC,1.0);
    // 点光/阴影域(#2420): 能量RT=全屏(光照是全屏后处理语义, 勿被ImageArea
    // 粒子RT/overlay矩形裁剪 — 天空线框scope上扩时光照圈跨界即被裁=分界线
    // 根因)。图片域px×k(图片AABB/粒子RT)+平移→全屏NDC(#2422: 光照圈贴图片
    // 内容, 拖动/缩放跟随 — 与overlay本体合成同域; pos已含布料deform位移)
    if(lightSpot){
        float2 pl=(pos.xy+po)*uLightScale.xy+uLightDomain.zw;
        float2 ndcL=pl/(uLightDomain.xy*0.5);
        o.pos=float4(ndcL.x,ndcL.y,depthNDC,1.0);
    }
    // ── 海洋3D水下判定 v2 (#9888 坐标对齐): billboard类型高度域 vs 波面
    //    (雨/雪/流光恒水上直绘, 入水由涟漪/水花表现; 水花贴波面上方)
    if (uOceanAlignA.x > 0.5) {
        float yW = oceanTypeHeightBB(type);
        o.vUnder = 1.0 - smoothstep(-uOceanAlignB.w, uOceanAlignB.w, yW);
        // ── #11328 波峰遮挡: 漂浮叶族(extra2.x>0.5)按实际屏幕位置 vs
        //    视线路径最高波峰(该列向地平线3点采样FFT波面图取max) —
        //    叶在波谷且视线穿过前方更高波峰 → vUnder→1 折射层(被浪遮挡);
        //    波峰叶直绘。深度遮挡关系=海洋FFT结果直读, 无自建计算。
        if (type <= 3u && pdF(base+24) > 0.5) {
            float2 iuvL = pos.xy * uOceanAlignC.xy + uOceanAlignC.zw;
            float pitchP = atan((uOceanAlignB.x - iuvL.y) * 2.0
                                * tan(max(uOceanAlignB.y, 1e-4) * 0.5));
            float cPxL = max(uOceanAlignA.w, 1.0);
            float dML = max(uOceanAlignA.z
                            * max(cPxL - pos.z, cPxL * 0.08), 1e-3);
            float pitchC = asin(clamp(-uOceanAlignA.y / dML,
                                      -0.9995, 0.9995));
            float hM = 0.0;
            [unroll] for(int kL = 0; kL < 3; kL++){
                float vL = lerp(iuvL.y, uOceanAlignB.x, 0.35 * kL);
                float4 sL2 = uOceanSurfV.SampleLevel(sVs0,
                               clamp(float2(iuvL.x, vL), 0.001, 0.999), 0.0);
                if(sL2.w >= 0.0) hM = max(hM, sL2.r);
            }
            // #11328 遮挡增强: 波峰张角×1.25权重 + 过渡带收窄(2H/d→0.8H/d)
            // — 旧带宽下巨浪叶vUnder≈0.5仅半透明变淡, 不是"被浪遮住"
            float angWave = asin(clamp(hM * 1.25 / dML, -0.5, 0.5));
            float angB = max(uOceanAlignB.w * 0.8 / dML, 0.004);
            o.vUnder = 1.0 - smoothstep(-angB, angB,
                                        pitchP - pitchC - angWave);
        }
    } else {
        o.vUnder = 0.0;
    }
    o.vBillRs = max(rs, 1.0);
    // (#2919) sv7电场 → FS: extra2=(能量,活动量s,boltSeed,强度S万伏/米);
    // extra3=(伙伴idx+1, 电弧剩余s, 面板半径px, 有效半径px)。
    // vFieldB.x=本体球半径px(超导体球壳基准=size), vFieldC.yz=伙伴位移px(贯通电弧)。
    o.vFieldA = float4(pdF(base + 24), pdF(base + 25), pdF(base + 26), pdF(base + 27));
    o.vFieldB = float4(size, fieldBright, pdF(base + 29), rs);
    o.vFieldC = float4(fieldBlink, 0.0, 0.0, partnerS);  // x=闪烁频率 w=伙伴强度(#14904主线数)
    if(type==4u && (int)texIdxF == 49 && pdF(base + 28) > 0.5){
        int pb = ((int)pdF(base + 28) - 1) * 32;
        float3 pp2 = float3(pdF(pb + 0), pdF(pb + 1), pdF(pb + 2));
        float vaT2 = uViewAngle;
        int emIdVa2 = (int)pdF(base + 21);
        if(emIdVa2 >= 0 && emIdVa2 < uEmitterWindCount)
            vaT2 = emitters[emIdVa2].viewParams.x;
        float t2 = clamp(vaT2, 0.0, 1.0);
        float pc2 = (t2 < 0.5) ? lerp(1.10, 0.0, t2 * 2.0)
                               : lerp(0.0, -0.50, (t2 - 0.5) * 2.0);
        float ca2 = cos(pc2), sa2 = sin(pc2);
        pp2 = float3(pp2.x, pp2.y * ca2 - pp2.z * sa2, pp2.y * sa2 + pp2.z * ca2);
        // (#14956)画布quad顶点按 roll 旋转(见上方 rot), UV轴相对屏幕轴同角旋转 ⇒
        // 伙伴位移必须反向旋转 -roll 换算到画布UV, 否则贯通线方向被roll转飞(实测天气
        // 闪电通道不再连接两端电极, 而在空中横甩一段)。
        float2 dP2 = float2(pp2.x - pos.x, pp2.y - pos.y);
        float crl = cos(-roll), srl = sin(-roll);
        o.vFieldC.yz = float2(dP2.x * crl - dP2.y * srl, dP2.x * srl + dP2.y * crl);
    }
    o.vUV = (meteor || (type==10u && vid < (uint)FIRE_VERTS)) ? uvq : qu[vi];
    o.vLifeRatio=life/max(initLife,0.001); o.vFlipScale=flipS;
    o.vSplash = vSplash;
    if(hue < 0.0){
        // 随机模型: 经典色 + 标记用贴图色 (绝不用 (-1,1,1) 伪青蓝!)
        // 烟花随机色已在 Emit 按 fireworks-master 烘焙进 typeColor (正 hue), 不应再走此分支
        o.vAtlasColor = 1;
        o.vColor = float4(typeClassicRGB(type), alpha);
    } else {
    float satOverride = frac(hue);
    float hueInt = floor(hue);
    hue = hueInt;
    float sat=0.8;
    if(type==0u)sat=0.7; else if(type==1u)sat=0.8; else if(type==2u)sat=0.22;
    else if(type==3u)sat=0.12; else if(type==4u)sat=0.95; else if(type==5u)sat=0.95;
    else if(type==6u)sat=0.0; else if(type==7u)sat=0.04; else if(type==8u)sat=0.03;
    else if(type==9u)sat=0.85; else if(type==10u)sat=0.95; else if(type==11u)sat=0.04;
    else if(type==12u)sat=0.08; else if(type==13u)sat=0.99;
    if(satOverride > 0.001) sat = satOverride;
    float litUse=lit;
    if((type==11u||type==12u) && sat>0.04) litUse=min(lit, 0.78);
    // 烟花: 银白保留; 彩色完整尊重粒子 H/S/L (非随机自定义主体色)
    if(type==13u){
        bool isSilver = (satOverride < 0.22 && lit > 0.82) || (sat < 0.22 && lit > 0.82);
        if(isSilver){ sat = 0.0; litUse = max(lit, 0.94); }
    }
    float h=hue/360.0;
    float C=(1.0-abs(2.0*litUse-1.0))*sat;
    float X=C*(1.0-abs(glMod(h*6.0,2.0)-1.0));
    float M=litUse-C*0.5;
    float3 rgb;
    if(h<1.0/6.0)rgb=float3(C,X,0);else if(h<2.0/6.0)rgb=float3(X,C,0);
    else if(h<3.0/6.0)rgb=float3(0,C,X);else if(h<4.0/6.0)rgb=float3(0,X,C);
    else if(h<5.0/6.0)rgb=float3(X,0,C);else rgb=float3(C,0,X);
    rgb+=M;
    if(type==13u){
        // 彩色归一保色相; 银白保持近白 RGB (勿 /peak 改变)
        bool isSilver = (max(rgb.r,max(rgb.g,rgb.b)) - min(rgb.r,min(rgb.g,rgb.b))) < 0.12;
        if(!isSilver){
            float peak = max(rgb.r, max(rgb.g, rgb.b));
            if(peak > 1e-4) rgb = rgb / peak;
        } else {
            rgb = float3(1.0,1.0,1.0); // 银星纯白
        }
        o.vColor = float4(rgb, alpha);
    } else {
        o.vColor=float4(rgb*(1.0+litUse*0.35),alpha);
    }
    }
    o.vTexIdx=(int)texIdxF;
    if(meteor){
        float4 sampleM = float4(frac(seed * 0.173), pdF(base+30), frac(seed * 0.713), pdF(base+31));
        o.vFieldA = float4(pdF(base+29), pdF(base+26), pdF(base+27), sampleM.y);
        o.vFieldB = float4(size, pdF(base+25), meteorSpeed, sampleM.w);
        o.vFieldC = float4(0.0,0.0,0.0,topSpark ? 1.0 : 0.0);
        [branch] if(topSpark && skyMode == 1 && skyCam.y > 0.0 && size > 0.01){
            // 米制斜入射轨迹，入射点在云顶之上，穿出点在云底之下。
            float baseM = skyFrame.z;
            float thickness = max(1.0, 2.0 * (skyWind.z - baseM));
            float topM = baseM + thickness;
            float elevation = clamp(skyCam.x * skyCam.y, 0.08, 1.42);
            float startY = topM * (1.22 + 0.26 * sampleM.w);
            float rangeM = startY / tan(elevation);
            float hfov = 2.0 * atan(tan(skyCam.y * 0.5) * skyCam.z);
            float heading = (sampleM.y - 0.5) * hfov * 0.86;
            float3 forward = float3(sin(heading),0.0,cos(heading));
            float3 side = float3(forward.z,0.0,-forward.x);
            float3 origin = rangeM * forward + float3(0.0,startY,0.0);
            // 方向由入射几何决定，模长为出生速度（km/s → m/s）。
            float fall = startY - 0.55 * baseM;
            float lateral = (heading < 0.0 ? 1.0 : -1.0) * rangeM * hfov * (0.12 + 0.26 * sampleM.z);
            float3 direction = side * lateral + forward * ((sampleM.x - 0.62) * 0.48 * rangeM)
                             - float3(0.0,fall,0.0);
            float3 velocity = normalize(direction) * (1000.0 * pdF(base+24) * meteorRate);
            float elapsed = max(0.0, initLife - life);
            float3 head = origin + elapsed * velocity;
            float2 center = projectMeteor(head);
            // 在真实投影上求尾端，避免近景和高速流星拉出跨屏尾线。
            float limitPx = meteorWakeLimit(size);
            wakeSec = min(elapsed, pdF(base+23));
            float2 tail = projectMeteor(head - velocity * wakeSec);
            if(length(center - tail) > limitPx){
                float lo = 0.0, hi = wakeSec;
                [unroll] for(int it = 0; it < 8; ++it){
                    float mid = 0.5 * (lo + hi);
                    float2 probe = projectMeteor(head - velocity * mid);
                    if(length(center - probe) <= limitPx) lo = mid;
                    else hi = mid;
                }
                wakeSec = lo;
                tail = projectMeteor(head - velocity * wakeSec);
            }
            // 云层照明范围独立于尾迹长度。
            float radiusPx = (skyPrev.z > 0.5 ? 0.16 : 0.035) * uScreenSize.y;
            float2 extent = abs(center-tail) * 0.5 + max(radiusPx, size * 1.2 * screenScale);
            float2 corner = 0.5 * (center+tail) + qo[vi] * (2.0 * extent);
            o.pos = float4(corner * 2.0 / uScreenSize, 0.0, 1.0);
            o.vUV = corner - center;
            o.vFieldC = float4(head,2.0);
            o.vFlipScale = velocity.x;
            o.vSplash = velocity.y;
            o.vBillRs = velocity.z;
            o.vFieldB.z = radiusPx;
            o.vUnder = 0.0;
        }
        if(hue < 0.0) o.vColor.rgb = 1.0;
    }
    o.vGlow=0.0;
    if(type==4u||type==5u)o.vGlow=1.0;else if(type==9u)o.vGlow=0.0;
    else if(type==10u)o.vGlow=0.0;else if(type==13u)o.vGlow=1.0;
    // 点光/阴影域粒子复用vGlow传能量标度sN(FS点光分支读; additive
    // 域流光不进pass 2c, vGlow语义不受影响)
    if(lightSpot) o.vGlow = sN;
    if(meteor){
        o.vSeed = max(0.0001, wakeSec); // 流星专用：投影限制后的余迹时长
        o.vGlow = max(0.0, initLife - life); // 流星专用：已飞行秒数
        o.vLifeRatio = saturate(life / min(0.16, max(0.001, 0.4 * initLife)));
    }
    float blinkFreq = 0.0;
    if(type==4u){
        // 风主钦定(#2240三轮): 流光全部分类(含流星/ember)统一受面板「闪烁频率」控制
        // — 无任何变体豁免; 唯一例外=昆虫星尘借道粒子(其发射器属昆虫, 参数=翅膀频率)
        int emIdB=(int)pdF(base+21);
        if(o.vDust > 0.5){
            blinkFreq = 3.0;   // 星尘子粒子: 保持原3Hz(非流光面板, 观感已验收)
        } else if(emIdB>=0 && emIdB<uEmitterWindCount){
            blinkFreq = clamp(emitters[emIdB].velParams.w, 0.0, 20.0);  // 面板闪烁频率(Hz)
        }
    }
    else if(type==5u) blinkFreq=1.5;
    else if(type==9u) blinkFreq=5.5;
    // Fire: 体积噪声自带闪烁, 不再用硬闪
    else if(type==13u) blinkFreq=4.0;
    if(type==4u && o.vDust < 0.5 && blinkFreq > 0.05){
        // 流光闪烁机制 = 烟花「闪烁半球」主粒子 (physics/species/fireworks.hlsl
        // seedT==1: 每tick按粒子种子重掷随机, 明/灭两态硬切换, 非平滑正弦);
        // tick率=面板频率Hz(0=恒亮), 灭相留余烬微光保光带连续
        float hsTw = frac(sin((seed + floor(uTime * blinkFreq)) * 0.019) * 43758.5453);
        float litTw = step(0.5, hsTw);   // 50%占空, per-particle随机相位(参考同款)
        float jrTw = frac(sin(seed * 0.031) * 24634.1);   // per-particle随机暗态深度
        float darkTw = 0.12 + 0.30 * jrTw;
        o.vBlink = lerp(darkTw, 1.0, litTw);
        return o;
    }
    if(blinkFreq > 0.5) {
        float phase = frac(sin(seed * 0.013) * 43758.5453) * 6.2831853;
        float t = uTime * 6.2831853;
        float blinkRaw = sin(blinkFreq * t + phase) * 0.6 + sin(blinkFreq * 2.7 * t + phase * 1.3) * 0.4;
        // 流光(4)闪烁基线0.60 — 真实炭火余烬围绕亮基准小幅波动
        // (旧基线0.3忽暗到30%如信号灯, 平均亮度也被砍~17%)
        // 标量if/else非三元 — 本文件历史上三元多次触发fxc优化器内部bug
        float bBase = 0.30;
        if(type==4u) bBase = 0.60;
        o.vBlink = bBase + (1.0 - bBase) * (0.5 + 0.5 * blinkRaw);
    } else {
        o.vBlink = 1.0;
    }
    return o;
}
