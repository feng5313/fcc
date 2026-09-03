#version 430 core
layout(std430,binding=0) readonly buffer ParticleBuffer{ float particleData[]; };
layout(std430,binding=6) readonly buffer MeshDrawIndices { uint meshIdx[]; };
layout(std430,binding=4) readonly buffer MeshData{vec4 meshVerts[];};
layout(std430,binding=5) readonly buffer MeshInfo{ivec4 meshInfo[17];};
// R10f: 非均匀变体偏移表 [type*12+variant]=展开顶点流内相对偏移
layout(std430,binding=11) readonly buffer MeshVarOff{int meshVarOff[];};
layout(std430,binding=7) writeonly buffer DbgVertDump { vec4 dbgDump[]; };  // R9n99m15 顶点dump
uniform int uDbgDumpOn = 0; // R9n99m15: 1=鱼变体3(texIdx65)展开顶点全变换rp回读
uniform vec2 uScreenSize;
uniform int uCurrentType;
uniform float uTime;
uniform float uViewAngle; // 0=俯视 … 0.5=平视 … 1=仰视
uniform float uTestOrtho = 0.0; // R9n69q: auto-test正交门控(1=相机拉远15倍压平透视, 视觉评估无近大远小失真)
uniform float uInsectDisplayMode; // 1=单粒子展示模式(头向上翅膀展平居中), 0=正式飞行(无影响)
uniform int uHaloPass; // 1=光晕溢出pass(mesh放大1.6x), 0=正常翅膀渲染
uniform vec4 uTypeVfx[17]; // 雪花等: 蓬松/闪光/翻滚 → 尺寸与外观 (昆虫type16已改per-emitter, 见下)
uniform int uHailPassMode = 0; // #1699: 雪雹陨pass二分 (1=flake quad only无深度 / 2=mesh变体only写深度)
// per-type 光照参数 (替代全局uLightDir)
uniform vec4 uTypeLight[17]; // [lightDirRoll, lightDirPitch, lightDirStr, envAmbientCoef]
uniform vec4 uTypeAniso[17];
uniform vec4 uTypeNormalWind[17];
// #1667 昆虫per-emitter参数: 粒子 extra.y=发射器索引 → 该发射器的vfx/光照/各向异性/法线
// (多昆虫发射器不再互相覆盖参数; 非昆虫类型仍用上面的per-type表)
// ⚠ 布局与 uploadEmitterData EmitterGPUData 严格一致 (13×vec4=208B)
struct EmitterGPU { vec4 posShape, sizeDir, velParams, typeParams, lifeParams, emitParams, extraParams, dirCone, windEnv, lightParams, anisoParams, normalWind, emitShift, viewParams; };
layout(std430, binding = 3) readonly buffer EmitterWindBuffer { EmitterGPU emitters[]; };
uniform int uEmitterWindCount; // 可用emitter条目数 (越界回退per-type表)
// #1686b: 云雾/烟雾 per-emitter 风致平流 — 外部风矢量(微风+声浪, 与面板风分离)
uniform vec2 uEnvWindExt; // 全局外部风叠加 (X右 Y上, 世界坐标)
uniform float uTypeWindFactor[17]; // per-type 风感度(回退: emitter无override时)
out vec2 vUV; out vec4 vColor; flat out int vTexIdx;
out float vLifeRatio; out float vGlow; out float vLight; out float vRim;
out float vBlink;
out float vNearFade;   // v51: 接近镜头淡出因子 (1=正常, 0=完全淡出)
flat out uint vType;
flat out int vAtlasColor;
out vec3 vLocalPos;
out vec3 vNormalVS;     // v50: 顶点法线(视图空间, 已含roll/pitch/camPitch)
out vec3 vNormalTrueVS; // #R9n45: 真实几何法线(盘面钳制前快照, 同链旋转) — FS软件背面剔除
out vec3 vTangentVS;    // 切线(视图空间) — mesh X方向经旋转
out vec3 vBitangentVS;  // 副切线(视图空间) — mesh Y方向经旋转
out float vSplash;
out vec3 vVel;          // 物理速度 → 体积平流
out float vSeed;
out float vAge;         // 1-lifeRatio
out float vInitLife;    // initLife(秒) — 供FS计算固定时间淡入淡出
out vec2 vImpact;       // 撞击方向 (雨飞溅偏置)
out float vImpactStr;   // 撞击/羽流强度 (shapeParam)
// #1667 昆虫per-emitter参数 → FS (flat: 发射器级别常量; main开头赋默认值)
flat out vec4 vEmLight;     // [lightDirRoll, lightDirPitch, lightDirStr, envAmbientCoef]
flat out float vCamPitch;   // #1699R9e: 视角俯仰角(弧度) — FS光源世界固定用
flat out vec4 vEmAniso;     // [anisoR, anisoG, anisoB, anisoStrength]
flat out vec4 vEmNormal;    // [normalMapOn, normalStrength, breezeScale, airwaveScale]
// #1686b: 云雾/烟雾 per-emitter 风致平流 (FS密度场滚动)
flat out float vWindDrv;    // 本粒子emitter的drive(0~1): |面板风|×风感度/12 与 外部风 取大
flat out vec2  vWindDir;    // 合成风向(单位向量, 世界X右Y上; 含微风+声浪)

// ── #1699R6h9 鱼群水波折射 (mode4固定位置): GL自有水波sim直采 (零CPU回读) ──
uniform sampler2D uRippleHF;   // GL水波sim纹理 RG32F (r=height), 域=全FBO [0,1]² v向上
uniform vec4 uRippleB;         // [水波透视vfxE, perturbance, 0, 0] (dx11ripples同源)
uniform vec4 uRippleC;         // [windDirX, windDirY, windAmp, 0] (#1652 风生微波同源)
uniform vec4 uRippleD;         // [turbAmp, windPhase, turbPhase, gustAmp]
uniform vec4 uRippleE;         // [0, 0, active, 0]

// #1652 风生微波折射偏移 (ps_render windRippleOffset 1:1移植, 图片UV空间)
float rippleHash(vec2 p){ return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453123); }
float rippleNoise(vec2 p){
    vec2 i = floor(p), f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = rippleHash(i);
    float b = rippleHash(i + vec2(1, 0));
    float c = rippleHash(i + vec2(0, 1));
    float d = rippleHash(i + vec2(1, 1));
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}
float rippleFbm(vec2 p){
    float v = 0.0, a = 0.5;
    for(int i = 0; i < 3; i++){ v += a * rippleNoise(p); p = p * 2.03 + vec2(11.7, 27.3); a *= 0.5; }
    return v;
}
float rippleDPhase(float k, vec2 dir, vec2 uv, float t, float spd){
    return dot(uv, dir) * k * 6.2831853 - t * spd;
}
vec2 windRippleOffset(vec2 iuv, vec3 w /*dirX,dirY,amp*/, vec4 tw /*turbAmp,windPhase,turbPhase,gustAmp*/){
    if(w.z <= 1e-5) return vec2(0.0);
    vec2 windDir = w.xy;
    float turbAmp = tw.x, windPhase = tw.y, turbPhase = tw.z, gustAmp = tw.w;
    float ampN = clamp(w.z / 0.9, 0.0, 1.0);        // 归一化风力 0~1
    float k1 = mix(110.0, 28.0, ampN);              // 主波长数 (低风毛细波→大风涌浪)
    float k2 = k1 * 2.2;                            // 细波层
    // 湍流调制: 波面强弱区域不均匀 (风浪的阵风带)
    vec2 tUv = iuv * 2.6 + windDir * windPhase * 0.35;
    float turb = rippleFbm(tUv + vec2(0.0, turbPhase * 0.18));
    float mod1 = 1.0 - turbAmp * 0.55 + turbAmp * 1.3 * turb;
    mod1 = max(mod1, 0.15);
    float amp = w.z * mod1 * (1.0 + gustAmp * 0.5); // 阵风: 幅度增强
    float ph = windPhase;
    float spd1 = mix(2.0, 6.5, ampN);               // 相速度随风速增大
    // #7834 domain warp: 波峰线弯曲消除平直栅纹
    vec2 wq = iuv * 3.5;
    vec2 warp = vec2(rippleFbm(wq + vec2(0.0, turbPhase * 0.11)),
                     rippleFbm(wq + vec2(5.2, 1.7 + turbPhase * 0.13))) - 0.44;
    vec2 wuv = iuv + warp * (0.8 / k1);
    const float ca = 0.9515, sa = 0.3048;           // cos/sin(17.5°) 双方向波列干涉
    vec2 dirB = vec2(windDir.x * ca - windDir.y * sa,
                     windDir.x * sa + windDir.y * ca);
    float w1  = sin(rippleDPhase(k1, windDir, wuv, ph, spd1));
    float w1b = sin(rippleDPhase(k1 * 1.15, dirB, wuv, ph, spd1 * 0.85) + 1.7);
    float w2  = sin(rippleDPhase(k2, windDir, wuv, ph, spd1 * 1.6) + rippleNoise(iuv * 9.0) * 2.7);
    // #7836 鱼鳞纹: 大风短峰交叉波列 (风力>3逐渐显现)
    float chop = clamp((ampN - 0.45) / 0.55, 0.0, 1.0);
    float w5 = 0.0;
    if(chop > 0.01){
        const float c35 = 0.8192, s35 = 0.5736;     // ±35°
        vec2 dirC = vec2(windDir.x * c35 - windDir.y * s35,
                         windDir.x * s35 + windDir.y * c35);
        vec2 dirD = vec2(windDir.x * c35 + windDir.y * s35,
                         -windDir.x * s35 + windDir.y * c35);
        float w3 = sin(rippleDPhase(k1 * 3.6, dirC, wuv, ph, spd1 * 1.45) + 2.3
                       + rippleNoise(iuv * 13.0) * 1.9);
        float w4 = sin(rippleDPhase(k1 * 4.7, dirD, wuv, ph, spd1 * 1.7) + 4.1
                       + rippleNoise(iuv * 17.0 + 7.7) * 1.9);
        w5 = (w3 + w4) * 0.5 * chop;
    }
    float slope = (0.62 * w1 + 0.38 * w1b + 0.55 * w2 + 0.75 * w5) * 0.62 * amp;
    vec2 crossV = vec2(-windDir.y, windDir.x) * (w2 + w5) * 0.15 * amp;
    return windDir * slope + crossV;
}
vec3 windSwellOffset(vec2 iuv, vec3 w /*dirX,dirY,amp*/, vec4 tw /*turbAmp,windPhase,turbPhase,gustAmp*/){
    // #1699R14 风浪涌浪VS专用版 (ps_render.hlsl windRippleOffset低通移植):
    // 只保留主波列w1+偏转列w1b (k1×1.15) — k2细波(×2.2)/w5鱼鳞纹(×3.6/4.7)
    // 波长<鱼mesh三角尺寸(30-60px), per-vertex采样必混叠(R12已实证) → 由FS
    // per-pixel全频版本承担; k1>80(微风毛细波,波长<屏宽/80)整体门控→0
    if(w.z <= 1e-5) return vec3(0.0);
    float ampN = clamp(w.z / 0.9, 0.0, 1.0);
    float k1 = mix(110.0, 28.0, ampN);
    float swellGate = 1.0 - smoothstep(40.0, 80.0, k1);   // 毛细波不进VS
    if(swellGate <= 0.001) return vec3(0.0);
    float turbAmp = tw.x, windPhase = tw.y, turbPhase = tw.z, gustAmp = tw.w;
    vec2 tUv = iuv * 2.6 + w.xy * windPhase * 0.35;
    float turb = rippleFbm(tUv + vec2(0.0, turbPhase * 0.18));
    float mod1 = 1.0 - turbAmp * 0.55 + turbAmp * 1.3 * turb;
    mod1 = max(mod1, 0.15);
    float amp = w.z * mod1 * (1.0 + gustAmp * 0.5);
    float spd1 = mix(2.0, 6.5, ampN);
    vec2 wq = iuv * 3.5;
    vec2 warp = vec2(rippleFbm(wq + vec2(0.0, turbPhase * 0.11)),
                     rippleFbm(wq + vec2(5.2, 1.7 + turbPhase * 0.13))) - 0.44;
    vec2 wuv = iuv + warp * (0.8 / k1);
    const float ca = 0.9515, sa = 0.3048;           // cos/sin(17.5°) 偏转列
    vec2 dirB = vec2(w.xy.x * ca - w.xy.y * sa, w.xy.x * sa + w.xy.y * ca);
    float w1  = sin(rippleDPhase(k1, w.xy, wuv, windPhase, spd1));
    float w1b = sin(rippleDPhase(k1 * 1.15, dirB, wuv, windPhase, spd1 * 0.85) + 1.7);
    float slope = (0.62 * w1 + 0.38 * w1b) * 0.62 * amp * swellGate;
    return vec3(w.xy * slope, slope);   // xy=折射偏移(与背景同量纲), z=波峰标量(焦散)
}
vec3 hsl2rgb(float h,float l,float s){
float C=(1.0-abs(2.0*l-1.0))*s,X=C*(1.0-abs(mod(h*6.0,2.0)-1.0)),M=l-C*0.5;
vec3 rgb;
if(h<1.0/6.0)rgb=vec3(C,X,0);else if(h<2.0/6.0)rgb=vec3(X,C,0);
else if(h<3.0/6.0)rgb=vec3(0,C,X);else if(h<4.0/6.0)rgb=vec3(0,X,C);
else if(h<5.0/6.0)rgb=vec3(X,0,C);else rgb=vec3(C,0,X);
return rgb+M;
}
vec3 meshClassicRGB(uint type){
if(type==6u)return vec3(0.96,0.97,0.98);
if(type==7u)return vec3(0.90,0.92,0.94);
if(type==8u)return vec3(0.93,0.94,0.95);
if(type==9u)return vec3(0.98,0.96,0.88);
if(type==10u)return vec3(1.0,0.45,0.08);
if(type==11u)return vec3(1.0);
if(type==12u)return vec3(0.25,0.24,0.22);
if(type==14u)return vec3(0.22,0.42,0.58);
 if(type==15u)return vec3(0.18,0.38,0.54);
  if(type==5u)return vec3(0.72,0.54,0.36); // #1679 飞鸟暖棕 (随机模型由贴图主导)
  if(type==16u)return vec3(0.40,0.60,0.95); // 昆虫默认蓝 (随机模型时由贴图主导)
  if(type==6u)return vec3(0.85,0.88,0.90); // #1699 鱼群银灰兜底 (FS主导真实着色)
 return vec3(1.0);
}
vec3 hash33(vec3 p){p=vec3(dot(p,vec3(127.1,311.7,74.7)),dot(p,vec3(269.5,183.3,246.1)),dot(p,vec3(113.5,271.9,124.6)));return -1.0+2.0*fract(sin(p)*43758.5453123);}
float perlin3D(vec3 p){vec3 i=floor(p),f=fract(p);vec3 u=f*f*(3.0-2.0*f);return mix(mix(mix(dot(hash33(i),f),dot(hash33(i+vec3(1,0,0)),f-vec3(1,0,0)),u.x),mix(dot(hash33(i+vec3(0,1,0)),f-vec3(0,1,0)),dot(hash33(i+vec3(1,1,0)),f-vec3(1,1,0)),u.x),u.y),mix(mix(dot(hash33(i+vec3(0,0,1)),f-vec3(0,0,1)),dot(hash33(i+vec3(1,0,1)),f-vec3(1,0,1)),u.x),mix(dot(hash33(i+vec3(0,1,1)),f-vec3(0,1,1)),dot(hash33(i+vec3(1,1,1)),f-vec3(1,1,1)),u.x),u.y),u.z);}
void main(){
// #1667: per-emitter varying默认值 (两处早退return路径也会写undefined — 统一先赋)
vEmLight=vec4(0.0); vEmAniso=vec4(0.0); vEmNormal=vec4(0.0);
// GPU-driven: 实例→压缩后的活粒子索引 (compact CS 每帧生成)
int pi=int(meshIdx[gl_InstanceID]);
// v58: bitonic排序填充槽哨兵=0xffffffff → 剔除 (防particleData越界读)
if(pi==int(0xffffffff)){
// v58: 哨兵槽 → 离屏丢弃 (bitonic排序填充的无效槽位)
gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vLight=0;vCamPitch=0;vRim=0;vBlink=1.0;vType=99u;vAtlasColor=0;vVel=vec3(0);vSeed=0.0;vAge=0.0;vImpact=vec2(0);vImpactStr=0.0;vWindDrv=0.0;vWindDir=vec2(0.0);return;
}
int base=pi*24;
float typeF=particleData[base+16];
float life=particleData[base+7];
float initLife=particleData[base+10];
vLocalPos=vec3(0); vSplash=0.0;
int ft=int(typeF);
 if(life<=0.0||(uCurrentType>=0&&ft!=uCurrentType)||(uCurrentType<0&&(ft==8||ft==9||ft==10||ft==13||ft==14||ft==15))){
// life耗尽/类型不匹配 → 离屏丢弃
gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vLight=0;vCamPitch=0;vRim=0;vBlink=1.0;vType=99u;vAtlasColor=0;vVel=vec3(0);vSeed=0.0;vAge=0.0;vImpact=vec2(0);vImpactStr=0.0;vWindDrv=0.0;vWindDir=vec2(0.0);return;
}
 int ti=clamp(uCurrentType>=0?uCurrentType:int(typeF),0,16);
 int sv=meshInfo[ti].x,nv=meshInfo[ti].y;
 // R10f(风主#8292指示废除"变体tri数一致"限制): 非均匀变体偏移表 —
 // meshVarOff[type*12+variant]=本type展开顶点流内相对偏移, [+10]=末项总数;
 // meshInfo[ti].z==0(且为多变体type) → 表模式: sv加表值, nv=相邻偏移差,
 // 各变体顶点数/tri数完全自由; z>0时保持旧均匀步长模式(零破坏兼容)
 float texIdxF_early = particleData[base+17];   // 提前: 变体表寻址需要
 int fvidx = (ti==16) ? clamp(int(texIdxF_early)-148,0,9)
           : (ti==5)  ? clamp(int(texIdxF_early)-52,0,9)
           : (ti==8)  ? clamp(int(texIdxF_early)-82,0,9)
           : (ti==6)  ? clamp(int(texIdxF_early)-62,0,9) : 0;
 bool varTab = (meshInfo[ti].z <= 0) && (ti==16 || ti==5 || ti==8 || ti==6);
 if(varTab){
     int v0 = meshVarOff[ti*12+fvidx];
     int v1 = (fvidx<9) ? meshVarOff[ti*12+fvidx+1] : meshVarOff[ti*12+10];
     sv += v0;
     nv = v1 - v0;
 } else {
     if(meshInfo[ti].z > 0 && (ti==16 || ti==5 || ti==8 || ti==6)) nv = meshInfo[ti].z;
 }
 if(nv<=0){gl_Position=vec4(0,-10,1,1);vBlink=1.0;vWindDrv=0.0;vWindDir=vec2(0.0);return;}
 // 单draw-call: 顶点超出该type(本变体)的mesh范围时跳过
 if(gl_VertexID>=nv){gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vLight=0;vCamPitch=0;vRim=0;vBlink=1.0;vType=99u;vAtlasColor=0;vVel=vec3(0);vSeed=0.0;vAge=0.0;vImpact=vec2(0);vImpactStr=0.0;vWindDrv=0.0;vWindDir=vec2(0.0);return;}
    int vi=gl_VertexID;
    // #1699R1 风主钦定: 雪flake(hv0-3) billboard化 — mesh薄盘随机翻滚永远侧对镜头
    // (实测呈"扁扁一条斜线"), gl_VertexID<6构造面向相机quad, 忽略mesh顶点d0/d1;
    // vUV四角映射[0,1]² 六芒星贴图直采; vi>=6出屏丢弃。
    // #1699: 雪雹陨pass二分 (uHailPassMode: 1=仅flake quad/无深度, 2=仅mesh变体/写深度)
    // flake是平面billboard, 与stale深度互相冲突(随机杀片元) → 独立无深度通道
    bool flakeBB = (ti==8 && clamp(int(texIdxF_early)-82,0,9)<=3);
    if(uHailPassMode==1 && !(flakeBB && vi<6)){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vLight=0;vCamPitch=0;vRim=0;vBlink=1.0;vType=99u;vAtlasColor=0;vVel=vec3(0);vSeed=0.0;vAge=0.0;vImpact=vec2(0);vImpactStr=0.0;vWindDrv=0.0;vWindDir=vec2(0.0);return;
    }
    if(uHailPassMode==2 && flakeBB){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vLight=0;vCamPitch=0;vRim=0;vBlink=1.0;vType=99u;vAtlasColor=0;vVel=vec3(0);vSeed=0.0;vAge=0.0;vImpact=vec2(0);vImpactStr=0.0;vWindDrv=0.0;vWindDir=vec2(0.0);return;
    }
    vec3 mpos; vec2 muv; vec3 mnor; vec3 mnorTrue;
    if(flakeBB){
        if(vi>=6){
gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vLight=0;vCamPitch=0;vRim=0;vBlink=1.0;vType=99u;vAtlasColor=0;vVel=vec3(0);vSeed=0.0;vAge=0.0;vImpact=vec2(0);vImpactStr=0.0;vWindDrv=0.0;vWindDir=vec2(0.0);return;
        }
        // quad角点: (0,1,2)/(3,4,5) 两三角 覆盖[-0.5,+0.5]²
        // (if-else链构造: 部分驱动对const数组动态索引退化→顶点塌缩成点→0像素)
        vec2 qc;
        if(vi==0)      qc=vec2(-0.5,-0.5);
        else if(vi==1) qc=vec2( 0.5,-0.5);
        else if(vi==2) qc=vec2( 0.5, 0.5);
        else if(vi==3) qc=vec2(-0.5,-0.5);
        else if(vi==4) qc=vec2( 0.5, 0.5);
        else           qc=vec2(-0.5, 0.5);
        mpos=vec3(qc,0.0);
        muv=qc+0.5;                            // UV[0,1]² → 六芒星贴图直采
        mnor=vec3(0.0,0.0,1.0);                // 恒面向相机(+Z), 平面自旋不改变法线
    } else {
        vec4 d0=meshVerts[(sv+vi)*2];
        vec4 d1=meshVerts[(sv+vi)*2+1];
        mpos=d0.xyz; muv=vec2(d0.w,d1.x); mnor=d1.yzw; mnorTrue=mnor;
    }
    vec3 pos=vec3(particleData[base+0],particleData[base+1],particleData[base+2]);
    // === 视角俯仰 (v52: 以平视为基准, 只旋转mesh不旋转粒子位置) ===
    // 需求来源: 风主要求视角参数 0=俯视(从上往下看), 0.5=平视(水平观察), 1=仰视(从下往上看)
    //           以0.5平视为基准对齐昆虫渲染和飞行的坐标系
    // 数据来源: #1699R6 per-emitter — 粒子归属emitter的viewParams.x (视角滑条per-slot,
    //           禁止全局: 旧uViewAngle全局uniform导致"调一个粒子视角所有粒子都变");
    //           无归属(emId越界)回退uViewAngle (仅特写/benchmark路径)
    // 原理: camPitchAng是绕X轴的旋转角度, 只应用于mesh顶点(Step3), 不旋转粒子位置pos.xy
    //       → 飞行方向在任何视角下都一致(屏幕上方=远, 下方=近)
    // 正确性: t=0→ang=+π/2(绕X轴+90°=俯视), t=0.5→ang=0(不旋转=平视), t=1→ang=-π/2(仰视)
    float camPitchAng = 0.0;
    float fishWaterF = 0.0;      // #1699R6 水面鱼标志 (折射/俯视/FS变暗共用)
    {
        int emIdVa = int(particleData[base+21]);
        float vaT = uViewAngle;
        if(emIdVa >= 0 && emIdVa < uEmitterWindCount)
            vaT = emitters[emIdVa].viewParams.x;
        // #1699R6 水面鱼 (发射器锚点在水面线框/图片水面内): 强制俯视 —
        // 风主#8039"水面范围的鱼都应该是俯视! 现在全是大侧视" (俯视=盘面对相机)
        if(emIdVa >= 0 && emIdVa < uEmitterWindCount)
            fishWaterF = emitters[emIdVa].viewParams.y;
        // type=6(鱼群) 且水面鱼 → 视角俯仰参数默认0.16
        // (#1699R9e 风主#8039"默认设为0.16": 滑条未动(默认0.5平视)时水面鱼用0.16
        //  61.2°斜俯视; 用户显式调整视角滑条后完全尊重用户值 — 默认值语义非强制)
        // R17修正: 旧type门控笔误>6.5&&<7.5=type7从未生效 → 改为鱼6
        float typeHere = particleData[base+16];
        bool fishVa = (typeHere > 5.5 && typeHere < 6.5);
        float t=clamp(vaT,0.0,1.0);
        if(fishVa){
            // showcase特写(viewParams.w>0.5): t=0.5侧视保旧特写观感
            float cvwVa = (emIdVa >= 0 && emIdVa < uEmitterWindCount)
                          ? emitters[emIdVa].viewParams.w : 0.0;
            if(cvwVa > 0.5) t = 0.5;
            else if(fishWaterF > 0.5 && abs(vaT - 0.5) < 0.001) t = 0.16;
        }
        // 分段线性插值: [0,0.5)→[+90°,0°], [0.5,1]→[0°,-90°]
        camPitchAng=(t<0.5)?mix(1.5708,0.0,t*2.0):mix(0.0,-1.5708,(t-0.5)*2.0);
        // 深度透视偏移: Z方向运动→屏幕Y偏移
        // 原理: 俯视时sin(ang)=+1 → pos.z>0(远处)的昆虫屏幕Y偏上(模拟高处更远)
        //       仰视时sin(ang)=-1 → pos.z>0的昆虫屏幕Y偏下
        //       平视时sin(ang)=0 → 仅靠透视投影自然缩放
        // R9n82: 鱼群深度透视衰减至25% — R17鱼纵深带小(±120px), 轻微视差
        float fishZGate = (typeHere > 5.5 && typeHere < 7.5) ? 0.25 : 1.0;
        float ca=cos(camPitchAng), sa=sin(camPitchAng);
        float depthShift = pos.z * sa * 0.3 * fishZGate;
        pos.y += depthShift;
        vCamPitch = camPitchAng;   // #1699R9e: 传给FS光源世界固定变换
        // #1699R9f2: 成对鳍(utag2胸/3腹)远侧镜像 — 镜像到近侧对称位置, 位置集合
        // 与近侧鳍完全重合(行波同相位零撕裂), over-blend叠加无观感差异
        // R9n76: 镜像加camPitch门控(abs(sin)<0.5=±30°平视带) — 俯视(va→0,
        // sin→1)时左右鳍一上一下对称展开是俯视特征, 镜像会吃掉上侧鳍
        // =俯视单鳍不对称根因(海豚top实锤); 侧视带内保持原镜像逻辑
        bool finPairFar = (muv.x > 2.0 && muv.x < 3.0 && mpos.x < 0.0)
                       || (muv.x > 3.0 && muv.x < 4.0 && mpos.x < 0.0);
        if(fishVa && finPairFar && abs(sin(camPitchAng)) < 0.5)
            mpos.x = -mpos.x;
    }
    float size=particleData[base+3];
    float roll=particleData[base+8],pitch=particleData[base+9];
    float shapeParam=particleData[base+14]; // angVel.z = aspect ratio or flatness
    float seed=particleData[base+13];       // angVel.y = seed
    vLifeRatio=life/initLife;
    vAge=1.0-vLifeRatio;
    vSeed=seed;
    vVel=vec3(particleData[base+4],particleData[base+5],particleData[base+6]);
    // === Per-particle shape deformation ===
    uint type=uint(typeF);
    // 烟/雾: w=随机上限; 每粒子用 seed 映射到 [30%,100%], 滑条立刻生效
    if(type==11u || type==12u){
        if(type==12u){
            // v58烟雾: size=CS物理累积值(含按年龄扩散生长); VS只做临终微胀
            // (禁用 szHi 重算覆盖 — 那会丢弃「扩散速度」按存续时间的生长)
        } else {
            float szHi=max(uTypeVfx[type].w, 0.0);
            float tSz=fract(seed*0.01713+seed*0.00137);
            size=mix(szHi*0.30, szHi, tSz);
            size=clamp(size, 0.0, 1000.0);
        }
        // 临终微胀: 消散时略散开, 配合 alpha 缓出, 避免「啪」灭
        // 与寿命后25%淡出对齐的微胀
        float fadeOut=smoothstep(0.0, 0.25, vLifeRatio);
        fadeOut=fadeOut*fadeOut*(3.0-2.0*fadeOut);
        size *= mix(1.22, 1.0, fadeOut);
    }
    float texIdxF = particleData[base+17];
    float seedN = fract(sin(seed*0.013)*43758.5453);

    // #1667 昆虫per-emitter参数: 按粒子发射器索引(extra.y)取本发射器的vfx/光照/各向异性/法线
    // 多昆虫发射器(不同variant)不再共享typeVfx_[16]/typeLight_[16]等被最后写入者覆盖的per-type值
    // #1699R6: 光照角度/强度/环境光 per-emitter 扩展到【所有类型】 —
    // 风主#8039"调一个粒子的光照所有粒子都会变"根因=旧per-type uTypeLight[17]聚合表
    // 同类型多emitter后写覆盖; 现在全部类型VS/FS按粒子归属emitter读取 (表仅越界回退)
    vec4 emVfx = uTypeVfx[16];   // 回退: per-type表 (单发射器/越界时行为与旧版一致)
    {
        int emId = int(particleData[base+21]); // extra.y = 发射器索引
        if(emId >= 0 && emId < uEmitterWindCount){
            if(type==16u){
                emVfx = vec4(emitters[emId].velParams.w,   // x=vfxA 翅膀频率
                             emitters[emId].velParams.y,   // y=vfxB 发光强度
                             emitters[emId].velParams.z,   // z=vfxC 鼠标吸引
                             uTypeVfx[16].w);
            }
            vEmLight  = emitters[emId].lightParams;
            vEmAniso  = emitters[emId].anisoParams;
            vEmNormal = emitters[emId].normalWind;
        } else {
            int ti = int(type);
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
        float longBend = bendV*bendV * (0.3 + seedN*0.5) * mix(0.4, 1.0, smoothstep(0.2, 0.8, aspect));
        mpos.z += longBend;
        // 横向不对称卷曲 (模拟叶子自然一侧弯曲更多)
        float asymCurl = (seedN-0.5) * 0.15;
        mpos.z += muv.x * asymCurl * 2.0;
        // 扭曲: 沿长度方向轻微扭转 (真实落叶特征)
        float twist = sin(muv.y*3.14 + seedN*6.28) * 0.05;
        mpos.x += twist * (1.0-aspect*0.5);
        mnor = normalize(vec3(mnor.xy * curlVar, mnor.z + longBend*0.3));
        // 细长叶增加纵向波浪
        if(aspect < 0.35){
            float wave = sin(muv.y*6.28 + seedN*6.28) * 0.10;
            mpos.z += wave * (1.0-aspect/0.35);
        }
    }

    if(type==2u){
        // === 蒲公英: 8+种形态, 根据texIdx变体变形 ===
        // 变体= texIdx - TEX_DAND_BASE(22), 取值0~9
        int variant = clamp(int(texIdxF) - 22, 0, 9);

        // 变体配置:
        // 0: 球形中等绒毛+柄  1: 半球长绒毛+柄  2: 盘形稀疏长绒毛+柄
        // 3: 伞形稀疏+种子     4: 球形稀疏      5: 团状杂乱
        // 6: 密绒毛            7: 宽伞无种子    8: 中伞无种子  9: 窄伞无种子
        int showStemArr[10] = int[10](1,1,1,0,0,0,0,0,0,0);
        int showSeedArr[10] = int[10](0,0,0,1,0,0,0,0,0,0);
        int modeArr[10]     = int[10](0,1,2,3,0,0,0,3,3,3);
        float fanAngArr[10] = float[10](3.14,3.14,3.14,1.2,3.14,3.14,3.14,1.4,0.9,0.5);
        float skipArr[10]   = float[10](0.0,0.0,0.3,0.3,0.4,0.0,0.0,0.3,0.3,0.3);
        float lenArr[10]    = float[10](0.8,1.0,1.0,0.9,1.0,0.7,0.6,0.9,0.9,0.9);
        float bendArr[10]   = float[10](0.05,0.08,0.03,0.03,0.04,0.2,0.08,0.04,0.03,0.03);

        bool vis = true;
        float utag = muv.x;

        if(utag <= 1.0){
            // === 绒毛顶点 (u=0基部 ~ u=1末端) ===
            vec3 ndir = normalize(mnor);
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
                float fh = fract(sin(dot(ndir, vec3(127.1,311.7,74.7))) * 43758.5453);
                if(fh < skipArr[variant]) vis=false;
            }

            if(vis){
                // 长度缩放: 沿径向方向缩放, 保持绒毛宽度不变
                // 分解mpos为径向分量和切向分量(宽度)
                vec3 radial = ndir * dot(mpos, ndir);  // 径向(沿绒毛长度方向)
                vec3 tangent = mpos - radial;           // 切向(绒毛宽度方向)
                mpos = radial * lenArr[variant] + tangent;
                // 弯曲: 末端横向偏移
                float bendN = sin(muv.x*4.0 + seedN*8.0) * bendArr[variant];
                vec3 perp = normalize(cross(ndir, vec3(0.01,1.0,0.01)));
                mpos += perp * bendN * muv.x;
                mnor = normalize(mpos + vec3(0.001));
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
            gl_Position = vec4(0,-10,1,1);
            vUV=vec2(0); vColor=vec4(0); vTexIdx=0;
            vLifeRatio=0; vGlow=0; vLight=0; vCamPitch=0; vRim=0; vType=99u;
            vWindDrv=0.0; vWindDir=vec2(0.0);
            return;
        }
    }

    if(type==3u){
        // === Paper: 10种形状变体, 从报纸到小纸屑 ===
        // variant = texIdx - TEX_PAPER_BASE(32), range 0~9
        int pvariant = clamp(int(texIdxF) - 32, 0, 9);
        // per-variant aspect ratio + shape mode
        // mode 0=rectangle, 1=triangle, 2=torn, 3=small scrap
        int pmode[10] = int[10](0,0,1,1,2,0,3,2,1,3);       // shape modes
        float paspect[10] = float[10](1.4,0.7,1.0,0.5,1.2,0.9,0.3,1.5,0.6,0.25);
        float pscale[10] = float[10](1.0,0.85,0.95,0.7,1.1,0.8,0.35,1.0,0.55,0.25);
        
        float asp = paspect[pvariant];
        float scl = pscale[pvariant];
        int mode = pmode[pvariant];
        
        mpos.x *= asp;
        mpos.xy *= scl;
        mpos.z *= (0.3 + seedN * 0.5);
        
        if(mode==1){
            // Triangle: cut one corner
            float cutDir = mod(float(pvariant), 2.0) > 0.5 ? 1.0 : -1.0;
            if(muv.y > 0.7 && muv.x * cutDir > 0.0){
                // clip upper-right or upper-left corner
                float t = (muv.y - 0.7) / 0.3;
                mpos.x -= sign(mpos.x) * t * scl * 0.5;
            }
        } else if(mode==2){
            // Torn edges: irregular boundary
            float tear = perlin3D(vec3(muv.x*8.0, muv.y*8.0, seed*0.1)) * 0.15;
            mpos.x += tear;
            mpos.y += perlin3D(vec3(muv.x*6.0+17.0, muv.y*6.0, seed*0.1)) * 0.1;
        } else if(mode==3){
            // Small scrap: crumpled
            mpos.z += perlin3D(vec3(muv.x*12.0, muv.y*12.0, seed*0.2)) * 0.2;
            mpos.x += perlin3D(vec3(muv.x*10.0+5.0, muv.y*10.0, seed*0.2)) * 0.08;
        }
        // Slight random bend for all
        float bendV = muv.y*2.0-1.0;
        mpos.z += bendV*bendV * (0.1 + seedN*0.2);
        mnor = normalize(vec3(mnor.xy, mnor.z + 0.3));
    }

    if(type==8u && !flakeBB){
        // #1699R1 雪雹陨: 冰雹(hv4/5)+陨石(hv6-9) mesh形变 (flake已billboard化不走此路径)
        // 冰雹: 原版拉伸+bump软面 / 陨石: 粗粝沟壑+随机弹道拉伸+灼热脉动
        int hv=clamp(int(texIdxF)-82,0,9);
        float irreg=clamp(uTypeVfx[8].z,0.0,1.5);
        float bump;
        if(hv<=5){
            // 冰雹: 原版软面不规则
            float sx[10]=float[10](1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00);
            float sy[10]=float[10](1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00);
            float sz[10]=float[10](1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00);
            if(hv==4){ sx[hv]=0.96; sy[hv]=1.05; }                    // 圆砾雹: 微纵横差
            else     { sx[hv]=1.04; sy[hv]=0.94; sz[hv]=1.04; }       // 辉光雹: 微棱鼓
            mpos *= vec3(sx[hv], sy[hv], sz[hv]);
            bump = perlin3D(mpos*2.8+vec3(seed*0.01))*(0.02+0.18*irreg);
            mpos += mnor * bump;
        } else {
            // 陨石: #1699R7(风主#8039: 4种陨石观感必须完全不同) 形状轮廓本质分化 —
            //   6陨铁=八面体化棱面钻石轮廓(L1球吸附+强沟壑) / 7熔岩核=球体+下方熔融滴垂
            //   8幽蓝星尘=光滑柔球(近零bump) / 9金焰焰星=泪滴彗头(尾侧锥形拉长)
            float bump;
            if(hv==6u){
                bump = perlin3D(mpos*4.5+vec3(seed*0.03))*(0.05+0.30*irreg)
                     - abs(perlin3D(mpos*8.0+vec3(uTime*0.2))) * 0.06 * irreg;
                mpos += mnor * bump;
                // 八面体化: 球面顶点径→L1球面(八面体) 62%吸附 = 棱面铁陨石轮廓
                vec3 nrm6 = normalize(mpos);
                float l1 = abs(nrm6.x) + abs(nrm6.y) + abs(nrm6.z);
                mpos *= mix(1.0, 1.25/max(l1, 0.4), 0.62);
                mpos.xz *= vec2(1.10, 0.94);            // 微扁 (铁陨石常见扁棱块)
            } else if(hv==7u){
                bump = perlin3D(mpos*3.6+vec3(seed*0.02))*(0.03+0.20*irreg);
                mpos += mnor * bump;
                mpos *= 1.35;                            // 沉缓巨石 (保留R5e)
                // 熔融滴垂: 下方(-Y)顶点向下外拉伸 (重力熔融垂泪)
                float drip7 = clamp(-normalize(mpos).y, 0.0, 1.0);
                mpos *= 1.0 + 0.22 * drip7*drip7 * (0.7 + 0.3*sin(uTime*2.0+seed*0.01));
                mpos.y -= drip7*drip7 * 0.28;
            } else if(hv==8u){
                bump = perlin3D(mpos*5.0+vec3(seed*0.05)) * 0.012;  // 近光滑柔球
                mpos += mnor * bump;
                mpos *= 0.78;                            // 疾速小陨 (保留R5e)
                mpos *= 1.0 + 0.03*sin(uTime*3.3+seed*0.013);       // 幽光呼吸
            } else {
                bump = perlin3D(mpos*4.0+vec3(seed*0.03))*(0.02+0.12*irreg);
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
        // === #1699R3 鱼群: 尾摆游动 + 身体波动 (变体=texIdxF-62; 真鱼形mesh) ===
        // UV分区: [0,1)尾鳍(上0-0.5/下0.5-1) [1,2)背鳍 [2,3)胸鳍 [3,4)腹鳍+二背+臀
        //         [4,5)身体(u内含沿体长t)
        // 渲染系: 头=-Z方向前进, X=左右侧扁, Y=背腹 → 游动波沿-Z传播
        // 鲸豚类(fsv5/6/9=海豚/鲸/海豚群): 水平尾鳍+纵向(垂直面)波动 — 基因学正确;
        // 鱼类(其余): 竖尾+侧向(水平面)波动
        int fsv = clamp(int(texIdxF)-62, 0, 9);   // int索引(L372数组下标必须整型)
        bool cetF = (fsv==5 || fsv==6 || fsv==9); // 鲸豚类: 垂直波动+尾鳍俯仰
        // #1699R9n8: 鳐(fsv4)盘面法线钳向+Y — 盘体低多边形环边界棱线=梳齿条纹。
        // #R9n15: 1.0完全钳死。#R9n16: z分量+0.02微正恒定 — 盘面垂直视线z≈0,
        // FS faceforward的z符号判定在对角线两侧三角形±抖动=翻转交替条纹(实锤),
        // 恒正z使faceforward恒不翻转
        // #R9n45: 此处旧钳制已删(R9n24"移到翼拍后"时残留的死代码 — 翼拍扰动
        // 基于钳制值计算+sway=0时污染mnorTrue真实法线快照), 权威钳制在动画块末尾
        // --- 物种体型morph (#1699R3: 真鱼形mesh自带形态, 此处归一不再叠加) ---
        mpos *= vec3(1.0, 1.0, 1.0);
        float phaseF = fract(seed * 0.013) * 6.2832;
        float swimHz = (fsv==0||fsv==7||fsv==8) ? 3.2 : (fsv==2) ? 2.0 : (fsv==3) ? 1.2
                     : (fsv==4) ? 1.1 : (fsv==5||fsv==9) ? 1.9 : (fsv==6) ? 0.55 : 1.4;
        {
            // 锁定变体: 面板 vfxA=尾摆频率Hz override (与昆虫/鸟同门控 extraParams.z>0.5)
            int emIdFs = int(particleData[base+21]);
            if(emIdFs >= 0 && emIdFs < uEmitterWindCount){
                if(emitters[emIdFs].extraParams.z > 0.5)
                    swimHz = emitters[emIdFs].velParams.w;
            }
        }
        bool glideFish = (swimHz < 0.02);       // 0=定帧展示外形(auto-test用)
        float sway = clamp(uTypeVfx[6].y, 0.0, 1.5); // #1699R6h6: 尾摆幅度迁vfxB —
                                                     // vfxC让位鼠标吸引(与昆虫/鸟同源, CS鼠标力块velParams.z)
                                                     // (旧vfxC尾摆+无吸引滑条=风主#8039"鼠标吸引要显示在面板")
        sway = clamp(sway, 0.0, 1.5);
        // R15(风主"摆动和游动速度完全不匹配,像蝌蚪"根治): 尾摆频率耦合游速 —
        // 真鱼生物力学Strouhal关系 f∝U^0.75。旧固定Hz=慢速游仍高频摆尾
        // (原地打水蝌蚪观感实锤), 快速游又摆不过来。kin=(spd/物种巡航速)^0.75,
        // vCr表与CS cs_physics 1434-1443同源; 限幅[0.40,1.65]保持各速度段生动
        float spdHs = length(vVel.xz);
        float vCrVs = (fsv==0)?90.0:(fsv==1)?38.0:(fsv==2)?70.0:(fsv==3)?64.0:(fsv==4)?42.0
                    : (fsv==5)?88.0:(fsv==6)?30.0:(fsv==7)?120.0:(fsv==8)?95.0:110.0;
        float kinF = clamp(pow(clamp(spdHs / max(vCrVs, 1.0), 0.12, 2.0), 0.75), 0.12, 1.65);
        // #1762(#8314-2根治"莫名疯狂摆动"): 相位源换CS swimPhase累加器(base+23) —
        // 旧 uTime*wFreq 中 wFreq随速度实时变化, 真实相位=∫wFreq·dt≠uTime*wFreq,
        // 速度波动时相位误差∝运行时长(10分钟后微小频率漂移=整周期跳变=疯狂
        // 摆尾实锤)。CS每帧swimPhase+=wFreq·dt严格积分连续, VS只读不再自积
        float swimPhase = particleData[base+23];
        // 慢速收鳍小摆 / 快速全幅 (真鱼慢游减小摆幅防"原地打水")
        // #1762: 下限0.40→0.12(慢游近乎停摆=静悬鱼), smoothstep平滑过渡
        sway = clamp(sway, 0.0, 1.5);
        sway *= mix(0.18, 1.05, smoothstep(0.12, 1.05, kinF));
        // #1762(#8314-2): 摆幅与转弯行为关联 — dYaw=体朝向yawCur(CS朝向状态机
        // EMA, base+15)与速度方向差(最短弧), 转弯越急摆幅越大(真鱼转弯C形启动
        // 大幅摆尾), 直线巡游只轻摆(根治"与游动行为无关的恒定浮夸摆动")
        float yawRawT = atan(-vVel.x, -vVel.z);
        float dYawT = particleData[base+15] - yawRawT;
        dYawT -= 6.2831853 * floor(dYawT * 0.15915494 + 0.5);   // 最短弧wrap到[-π,π]
        float turnF = clamp(abs(dYawT) / 0.5, 0.0, 1.0);
        sway *= (1.0 + 0.8 * turnF);
        // --- R16尾鳍俯视水平化: 竖叉/圆尾(tMode0, 非鲸豚非鳐)在渲染系为竖直
        //     平面(x≈0, y背腹×z体长展开) — 俯视(camPitch→+90°)下侧边对相机=
        //     细缝不可见 → 绕local-z(体长轴)roll 90°展平成水平扇(真鱼俯视尾鳍
        //     完全展开); 侧视(camPitch→0)保持竖直真侧影; 先展平后wag: 水平
        //     扇的wag(x,dz绕y旋)=面内侧摆=真鱼俯视尾摆。视角形状非动画,
        //     不受glideFish定帧门控(定帧展示俯视外形同样水平) ---
        if(muv.x < 1.0 && !cetF && fsv != 4){
            float tailFlatF = smoothstep(0.55, 0.82, sin(camPitchAng));
            if(tailFlatF > 0.001){
                float angTF = 1.5707963 * tailFlatF;
                float cTF = cos(angTF), sTF = sin(angTF);
                float xOldTF = mpos.x, yOldTF = mpos.y;
                mpos.x = cTF * xOldTF - sTF * yOldTF;
                mpos.y = sTF * xOldTF + cTF * yOldTF;
                float nxTF = mnor.x, nyTF = mnor.y;
                mnor.x = cTF * nxTF - sTF * nyTF;
                mnor.y = sTF * nxTF + cTF * nyTF;
            }
        }
        // (R10c: 旧bodyWavePh/wag驻波相位已废 — 尾鳍摆动相位统一为
        //  身体行波尾端ωt+φ-2.33, 见下方wagW)
        if(!glideFish){
            // --- 鳐鱼(fsv4): 宽翼纵向拍动 (body双翼以|X|增益; 盘半宽0.62len归一) ---
            if(fsv==4){
                float wingK = clamp(abs(mpos.x)/0.25, 0.0, 1.4);
                mpos.y += sin(swimPhase*0.9 + phaseF) * 0.30 * sway * wingK*wingK;
                // #1699R9n24: mnor扰动补乘sway(旧无sway=sway0静止时法线仍整体倾斜)
                mnor = normalize(vec3(mnor.x, mnor.y + cos(swimPhase*0.9+phaseF)*0.4*sway*wingK*wingK, mnor.z));
            }
            // --- 尾鳍整体摆动: 鱼类绕Y轴左右摆 / 鲸豚绕X轴上下拍 ---
            // #R9n69: rootZ按物种体长计算(新mesh尾根锚定t=0.965, y居中后渲染系z≈0.465len)
            //         鳍根增益归零(根部=体表锚定点静止贴体, 摆幅沿弦向渐增)
            if(muv.x < 1.0){
                float lenF = (fsv==0)?0.34:(fsv==1)?0.60:(fsv==2)?0.80:(fsv==3)?0.90:(fsv==4)?0.40
                           : (fsv==5)?0.62:(fsv==6)?0.94:(fsv==7)?0.30:(fsv==8)?0.36:0.52;
                // R9n79: rootZ 0.465→0.455 对齐 R9n76 尾鳍根锚定 t=0.965→0.955
                // (轴点偏差0.01len=摆动时尾鳍绕错位轴旋转→与尾柄穿插/白缝, 风主
                //  #8255"后视图尾部穿模"根因之一)
                // R9n86d: 根锚定 t=0.955→0.97 → rootZ 0.47 同步
                float rootZ = 0.470 * lenF;
                float gain = muv.y;
                // R10c(#8234动画脱节续): 尾鳍摆动相位=身体行波尾端(tAlong≈0.97)
                // 相位ωt+φ-2.33 — 旧驻波-1.2/-4.4残留全废; 尾鳍=尾柄行波的刚体
                // 延伸(真鱼尾鳍近刚体+叶面微柔), 整叶同相位整体摆✓
                // R10c: pitchDamp(俯视×0.25)删除 — 俯视=主验收视角, 尾鳍拍动
                // 必须俯视全幅可见
                // R12(A2根治): 尾摆幅度回归真鱼生物力学 — 旧0.55rad旋转+0.17刚体位移
                // 双重叠加=尾尖横摆≈50%体长=风主"横向大幅晃动"实锤; 真鱼尾尖摆幅
                // 10-20%BL。新: 旋转0.22rad(尖摆≈0.22×尾长)+刚体位移0.17(与身体行波
                // 尾端严格连续) → 总尖摆≈22-25%BL
                float wagW = sin(swimPhase + phaseF - 2.33);
                float angT = wagW * 0.22 * sway * mix(0.0, 1.0, pow(clamp(muv.y,0.0,1.0), 1.2))
                           * ((fsv>=7)?1.25:1.0);   // 群鱼摆幅略大更灵动; 根增益0=贴体静止
                float dz = mpos.z - rootZ;
                // 位移幅度=身体行波tAlong=1端点(0.020+0.105=0.125×sway)严格一致
                // (R12c: 旧0.17与新env 0.125失配=扇尾-尾柄11px错位间隙实锤)
                float tailShift = wagW * 0.125 * sway;
                if(cetF){
                    // 鲸豚: 尾鳍俯仰 (绕X轴, 水平尾鳍上下拍水)
                    float cy2 = cos(angT), sy2 = sin(angT);
                    float ryA = cy2 * mpos.y - sy2 * dz;
                    float rzA = sy2 * mpos.y + cy2 * dz;
                    mpos.y = ryA + tailShift;
                    mpos.z = rootZ + rzA;
                    mnor = normalize(vec3(mnor.x,
                                          mnor.y*cy2 - mnor.z*sy2,
                                          mnor.y*sy2*0.4 + mnor.z*cy2));
                } else {
                    // 鱠类: 尾鳍侧摆 (绕Y轴)
                    float ca2 = cos(angT), sa2 = sin(angT);
                    float nxA = ca2 * mpos.x + sa2 * dz;
                    float nzA = -sa2 * mpos.x + ca2 * dz;
                    mpos.x = nxA + tailShift;
                    mpos.z = rootZ + nzA;
                    mnor = normalize(vec3(mnor.x*ca2 - mnor.z*sa2,
                                          mnor.y,
                                          mnor.x*sa2*0.4 + mnor.z*ca2));
                }
            } else {
                // --- 身体行波: 鱠侧向 / 鲸豚纵向 (幅度头0→尾柄大) ---
                // #1709 v26: u≥6为眼球网格顶点 — 钳回头部区(眼球随头不随尾摆)
                float tBodyF = clamp(max(min(muv.x, 4.999), 4.001) - 4.0, 0.0, 1.0);
                // #1762(风主#12:52钦定"把鱼尾鱼鳍和身体合并成一个mesh"): 鳍区
                // (u∈[1,4))按解剖站ufrac取行波相位/幅度 — 鳍根与体表严格同步
                // 运动。旧钳tAlong=0(头部刚体站)使体表行波时鳍根零位移→鳍-体
                // 接缝持续撕裂错位+鳍面相对身体扭动="抹布"观感真根因。新u编码
                // u=tag+tRoot(#8317), ufrac=鳍根解剖站=体表同站; 膜缘(v→1)沿
                // 弦向×0.07小滞后=柔性膜随波弯曲(真鱼鳍膜)
                float uvFrac = muv.x - floor(muv.x);
                float tAlong = (muv.x >= 5.5) ? 0.10
                             : (muv.x >= 1.0 && muv.x < 4.0)
                               ? clamp(uvFrac - muv.y * 0.07, 0.0, 1.0)
                               : tBodyF;
                // #1699R9e(DEBUG28 sway=0对照实锤): 行波位移在俯视(无粒子内深度
                // 测试)下每环台阶墙面光照=背脊梯形板锯齿。两重治理:
                // 1) 幅度全局降标0.16→0.075(真鱼体波5-10%len, 旧16%过量)
                // 2) 俯视时蛇形再衰减40%(尾鳍拍动保留动感, 侧视全幅)
                // #1699R9l(风主连日指出的"贯穿全身等距竖条纹/模型破裂感"根治):
                // 旧行波 sin(ωt-tAlong×4.4) 的空间频率项使相邻环位移差=台阶墙面,
                // 41环等距明暗竖条纹(sw ay0对照实锤), 着色掩盖(ridgeD)治标不治本。
                // R10c(A3风主#8039"大部分鱼游动完全没有身体摆动像个木棍"根治):
                // Lighthill BCF行波 — ①真行波恢复空间频率项kSpatial=2.4rad(整身
                // ≈0.75波长, 真鱼0.7-1.0波长); 旧"驻波"(全后段同相位)=整段刚体
                // 平移零波动感=木棍观感直接根因。②幅度包络Carangiform: 头0.025→
                // 尾0.17(真鱼体波5-17%len)。③删除俯视×0.25衰减 — 风主"以俯视图
                // 为基准", 俯视是主验收视角, 衰减=俯视木棍直接根因。
                // (旧竖条纹根因=4.4rad高空间频率×0.16幅度的环间位移台阶光照;
                //  新2.4rad波长4.5环+法线解析倾斜=平滑波动光影无台阶)
                // R12(A2): 幅度包络 0.025/0.145→0.020/0.105 — 尾端0.169=21%BL过大
                // (真鱼尾柄侧摆10-20%BL上限; 与尾摆0.22rad叠加后总摆动回归真鱼量级)
                // #1762(#8314-3种类特征): 包络指数per-species — 鲨/鲸(fsv3/6)头部
                // 近刚性尾端大摆(thunniform高速推进, envPow2.2头0.012); 小型群游鱼
                // (fsv0/7/8)全身参与波动(轻快灵动, envPow1.5头0.025); 其余中间1.6头0.020
                float envPowF = (fsv==3||fsv==6) ? 2.2 : (fsv==0||fsv==7||fsv==8) ? 1.5 : 1.6;
                float headEnvF = (fsv==3||fsv==6) ? 0.012 : (fsv==0||fsv==7||fsv==8) ? 0.025 : 0.020;
                float swayEnv = (headEnvF + 0.105 * pow(tAlong, envPowF)) * sway;
                float wavePhase = swimPhase + phaseF - tAlong * 2.4;
                if(cetF) mpos.y += sin(wavePhase) * swayEnv;
                else     mpos.x += sin(wavePhase) * swayEnv;
                // #1762: 转弯C形侧偏 — 尾甩向转弯外侧(dYaw=朝向-速度向, 右转
                // dYaw>0尾偏-X=外侧; 真鱼转弯身体C形弯曲尾甩外=蹬水启动)
                mpos.x += -sign(dYawT) * turnF * 0.04 * sway;
                // 行波法线解析倾斜 — 表面x=A(t)sin(ωt-k·t): ∂x/∂t=-A·k·cos(phase)
                // 波峰波谷表面倾角±~20°(尾端) → 光影随波流动=活鱼感
                // (旧驻波斜率恒0=法线不变=刚体平移光影=木棍)
                float slopeW = -swayEnv * 2.4 * cos(wavePhase);
                float cnW = cos(slopeW), snW = sin(slopeW);
                if(cetF) mnor = normalize(vec3(mnor.x,
                                               mnor.y*cnW - mnor.z*snW,
                                               mnor.y*snW + mnor.z*cnW));
                else     mnor = normalize(vec3(mnor.x*cnW - mnor.z*snW,
                                               mnor.y,
                                               mnor.x*snW + mnor.z*cnW));
                // #1762: 旧"鳍被动随流抖动"(弦向相位差波浪=抹布)与turnF侧偏
                // 均已废除 — 鳍区现走完整行波+C形偏移(上方tAlong=解剖站),
                // 鳍=身体mesh一部分, 无任何独立鳍动画路径
            }
            // #1699R9n24: 鳐(fsv4)盘面法线恒定+Y — 移到翼拍/行波扰动之后(旧531行
            // 钳制被翼拍mnor扰动覆盖: cos(uTime)×0.4×wingK²无sway系数=盘面法线
            // 整体倾斜45°="斜立盘面"+faceforward z符号抖动=梳齿条纹双元凶)。
            // z分量+0.02微正恒定使faceforward恒不翻转
            // #R9n45: 真实几何法线快照(钳制前) — 钳制只服务光照(防梳齿条纹),
            // 遮挡判定(FS软件背面剔除)必须用真实法线, 否则腹片伪装背片=剔除失效
            mnorTrue = mnor;
            if(fsv==4 && muv.x>4.001 && muv.x<4.999){
                mnor = vec3(0.0,1.0,0.02);
            }
        }
    }

    if(type==5u){
        // === #1679 飞鸟: 柔性扇翅 + per-species体型变形 (#7912重做) ===
        // 鸟mesh UV分区: [0,1)翅内段 [1,2)翅外段 [2,3)尾 [3,4)头颈 [4,5)身体
        // 单对大翅(mesh 6列细分): 扇动角沿utag从翅根→翅尖渐变(相位滞后)=柔性鞭动
        float utag = muv.x;
        int bsv = clamp(int(texIdxF) - 52, 0, 9); // 鸟种 (TEX_FLY_BASE=52)
        float phaseB = fract(seed * 0.013) * 6.2832;
        // 扇翅频率: 随机用鸟种表; 锁定变体用面板 vfxA (0=滑翔)
        float flapHzB = (bsv==0||bsv==6) ? 8.0 : (bsv==1) ? 5.0 : (bsv==2) ? 1.5
                      : (bsv==3||bsv==7) ? 2.0 : (bsv==4) ? 2.0 : (bsv==5) ? 6.0
                      : (bsv==8) ? 3.6 : 3.0;
        {
            int emIdB = int(particleData[base+21]);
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
        float phMod = mod(phRaw, 6.2831853);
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
            // === 柔性: 相位滞后+幅度增益沿翅展分布 (#R3收敛: 柔软过度→适度) ===
            // 翅尖滞后0.10周期(~36°), 幅度×1.10(轻微甩动)
            float lagT = wingT * 0.10;                            // 相位滞后(周期比)
            float phLag = phRaw - lagT * 6.2831853;
            float phLagMod = mod(phLag, 6.2831853);
            float flap01Lag;
            if(phLagMod < 3.14159) flap01Lag = phLagMod / 3.14159;
            else flap01Lag = 1.0 - smoothstep(0.0, 1.0, (phLagMod - 3.14159) / 3.14159);
            float ampGain = 1.0 + wingT * 0.10;                   // 翅尖幅度增益(轻)
            // 角度插值: 翅根角(滞后小)→翅尖角(滞后大+增益)
            float angRoot = flap01B * flapRangeB + flapMinB;
            float angTip  = flap01Lag * flapRangeB * ampGain + flapMinB;
            float angB = mix(angRoot, angTip, wingT);
            // 前缘俯仰扭转: 轻微攻角变化 (#R3 0.18→0.10)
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
    }

    if(type==16u){
        // === v21: 昆虫翅膀扇动 — 大幅3D运动+强扭转+强身体颠簸 ===
        float utag = muv.x;
        int isv = clamp(int(texIdxF) - 148, 0, 9);
        float phase = fract(seed * 0.013) * 6.2832;
        // v38: wingFreq = 每秒振动次数(Hz), 乘2π转为角频率
        // #1667: per-emitter (emVfx.x) — 多昆虫发射器各自翅膀频率, 不再互串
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
            // v21: 扇翅角度范围 — 从水平下方到竖直上方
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
            float wingU_val = fract(utag);
            float wingDist = wingU_val;  // 0=翅根, 1=翅尖
            float ca = cos(ang), sa = sin(ang);
            float px = mpos.x;
            // 基础旋转: 绕Z轴 — X→Y (翅膀上下拍动)
            mpos.x = ca * px - sa * mpos.y;  // x' = cos*x - sin*y (y初始=0 → cos*x)
            mpos.y = sa * px + ca * mpos.y;  // y' = sin*x + cos*y → 翅尖(x大)上下扇动
            // mpos.z不变(翅宽方向=身体前后, 不参与扇动)
            // 风主要求: 翅膀平坦! 删除扭转(twist) — 扭转造成翅尖弯曲
            // 法线同步旋转 — 绕Z轴(与位置相同的旋转矩阵)
            // 数据来源: mnor(Mesh空间法线, 翅膀初始=(0,1,0))
            // 原理: 绕Z轴旋转: N'=(Nx*cos-Ny*sin, Nx*sin+Ny*cos, Nz)
            // 正确性: 初始法线(0,1,0) → (-sin(ang), cos(ang), 0)
            //         法线随扇动从正Y(背部朝天)倾斜 → 光照随扇动变化 ✓
            float norX_old = mnor.x, norY_old = mnor.y;
            mnor.x = norX_old * ca - norY_old * sa;
            mnor.y = norX_old * sa + norY_old * ca;
            mnor = normalize(mnor);
            // v35b: Z-sort纯靠mesh顶点顺序(后翅先画,前翅后画), VS不做z偏移
        }
    }

    // ===== 体积粒子: 单位盒仅作 raymarch 包围盒, 外观完全由物理驱动密度场 =====
    float splashW = particleData[base+23];
    vec3 pVel = vec3(particleData[base+4], particleData[base+5], particleData[base+6]);
    float impactStr = shapeParam;
    vec2 impactDir = vec2(particleData[base+12], particleData[base+15]); // pitchVel, yawVel 复用为撞击方向
    float volExtX = 1.0; // 保存云雾ext.x供VS size补偿
    // #1686b: 云雾/烟雾 per-emitter 风致平流drive/风向 —
    // 与物理CS同公式: drive=max(|emitter面板风|×风感度/12, 归一化外部风),
    // 外部风归一用 本emitter 的微风/声浪系数(emitters[emId].normalWind.zw),
    // 越界回退 per-type 表(uTypeNormalWind)。彻底消除类型间互串
    // (旧版FS全局uCloudWindDrv取首个emitter → 改烟雾参数影响云雾)。
    vWindDrv = 0.0;
    vWindDir = vec2(0.0);
    if(type==11u || type==12u){
        int emIdW = int(particleData[base+21]); // extra.y = emitter索引
        float wfLoc = uTypeWindFactor[min(type, 16u)];
        float bScale = uTypeNormalWind[min(type,16u)].z;
        float aScale = uTypeNormalWind[min(type,16u)].w;
        vec2 emWind2 = vec2(0.0); // 无归属(越界): 面板风不可知 → 0(仅外部风路径)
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
        // #1686h: 面板风drive倍率与物理CS一致 — 烟雾×5, 云雾×2
        // (低风更快达到可见平流; 封顶clamp 0~1保持上限不变)
        float mulLoc = (type==12u) ? 5.0 : 2.0;
        float drv = clamp(length(emWind2) * wfLoc * mulLoc / 12.0, 0.0, 1.0);
        vWindDrv = max(drv, max(bN, aN));
        vec2 wSum = emWind2 + uEnvWindExt; // 面板风 + 外部风(微风+声浪)
        vWindDir = (dot(wSum, wSum) > 1e-10) ? normalize(wSum) : vec2(0.0);
    }
    // #1699R6: 鱼群水下暗度 — 水面鱼(发射器锚点在水面范围)在水波下方渲染,
    // 按深度渐暗(水面0.30 → 深处0.75); 非水面鱼=0(不变暗)。
    // 复用vWindDrv槽位(t6不消费云雾平流drive, 互不冲突), FS vType==6分支读取
    if(type==6u && fishWaterF > 0.5){
        int emIdDk = int(particleData[base+21]);
        if(emIdDk >= 0 && emIdDk < uEmitterWindCount){
            float waterYDk = emitters[emIdDk].viewParams.z;          // 水面线y(发射器中心)
            float ryDk = max(abs(emitters[emIdDk].sizeDir.y), 60.0); // 水域半径
            float depthDk = clamp((waterYDk - pos.y) / max(ryDk * 1.1, 80.0), 0.0, 1.0);
            vWindDrv = mix(0.30, 0.75, depthDk);
        }
    }
    if(type==7u||type==9u||type==10u||type==11u||type==12u||type==14u||type==15u){
        vec3 ext = vec3(1.0);
        float vlen = length(pVel.xy);
        float ageLoc = clamp(1.0 - vLifeRatio, 0.0, 1.0);
        if(type==7u && splashW < 0.5){
            // 雨丝: mesh 必须是宽松 AABB (禁止极细盒破坏 raymarch 归一化)
            // 细丝外形 100% 由 FS dens 决定
            float stretch = 1.55 + clamp(vlen/200.0, 0.0, 1.6);
            ext = vec3(0.42, stretch, 0.42);
        } else if(type==7u && splashW < 1.5){
            // 雨落地水花: 与独立水花同 AABB
            float s = 1.15 + 0.35*ageLoc;
            ext = vec3(s*1.45, s*1.35, s*0.75);
            pitch = 0.0; roll = 0.0;
        } else if(type==7u){
            // 雨落地水波: 与独立水波同 AABB
            float s = 1.25 + 0.55*ageLoc;
            ext = vec3(s, 0.55 + 0.12*ageLoc, s);
            pitch = 0.0; roll = 0.0;
        } else if(type==14u){
            // 水花皇冠域: 更宽更高, 容纳冠环+飞沫
            float s = 1.15 + 0.35*ageLoc;
            ext = vec3(s*1.45, s*1.35, s*0.75);
            pitch = 0.0; roll = 0.0;
        } else if(type==15u){
            // 独立水波: 扁盘但仍需厚度命中 raymarch (形状不变)
            float s = 1.25 + 0.55*ageLoc;
            ext = vec3(s, 0.55 + 0.12*ageLoc, s);
            pitch = 0.0; roll = 0.0;
        } else if(type==9u){
            float lenMul = 0.85 + 0.50*clamp(uTypeVfx[9].x,0.0,1.5);
            float jagMul = 0.90 + 0.40*clamp(uTypeVfx[9].y,0.0,1.5);
            ext = vec3(1.15*jagMul, 2.50*lenMul, 1.15*jagMul);
            pitch = 0.0; roll = 0.0;
        } else if(type==10u){
            // 按火焰种差改 AABB: 火炬瘦高 / 地火扁宽 / 喷射细长
            int fsv=clamp(int(texIdxF)-102,0,9);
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
            ext = vec3(fat*(1.0+0.12*ageLoc+turb), tall*(1.05+0.30*rise), fat*(1.0+0.12*ageLoc+turb));
            pitch = 0.0; roll = 0.0;
        } else if(type==11u || type==12u){
            // 云雾/烟雾分流包围盒: typeSteam(蒸汽/云雾)=扁盒横向铺展(保留原逻辑); typeSmoke(升腾烟)=竖直高盒烟柱(新)
            int cloudSV = int(clamp(texIdxF - (type==11u ? 112.0 : 122.0), 0.0, 9.0));
            if(type==12u){
                // v58 升腾烟系: 方形bbox(XZ=Y等宽, 非竖直拉高); 宽窄按variant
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
                ext = vec3(smkFat, 1.0, smkFat); // 方形bbox: X=Y=Z等比例(雾/烟横向铺展)
            } else {
                // typeSteam(蒸汽/云雾): 保留原扁盒逻辑(横向铺展)
                if(cloudSV==5) ext = vec3(1.60, 0.40, 1.60);   // 棉花白云: 宽厚比4:1
                else if(cloudSV==4) ext = vec3(2.00, 0.50, 2.00); // 水汽白云: 宽厚比4:1
                else ext = vec3(2.00, 0.50, 2.00);              // 蒸汽/雾气: 扁平, 宽厚比4:1
            }
            volExtX = ext.x;
            pitch = 0.0; roll = 0.0;
        } else {
            float squash = clamp(impactStr*0.12, 0.0, 0.25);
            ext = vec3(0.85+squash, 0.85-squash*0.35, 0.85+squash);
        }
        // 先保存单位局部位 (供 FS raymarch 一致归一化), 再施 ext 到裁剪空间
        vec3 localUnit = mpos;
        mpos *= ext;
        // 雨丝体积域对齐速度方向
        if(type==7u && splashW < 0.5){
            if(vlen > 1.0){
                vec2 dir = pVel.xy / vlen;
                float ang = atan(dir.x, -dir.y);
                float ca=cos(ang), sa=sin(ang);
                vec3 p0 = mpos;
                mpos = vec3(ca*p0.x + sa*p0.y, -sa*p0.x + ca*p0.y, p0.z);
                localUnit = vec3(ca*localUnit.x + sa*localUnit.y, -sa*localUnit.x + ca*localUnit.y, localUnit.z);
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
    mat3 mx=mat3(1,0,0,0,cp,-sp,0,sp,cp);  // Rx(pitch)
    mat3 mz=mat3(cr,-sr,0,sr,cr,0,0,0,1);  // Rz(roll)
    vec3 rp; vec3 rn; vec3 rtan; vec3 rbit; vec3 rnr;
    if(flakeBB){
        // #1699R1 billboard: 跳过3D roll/pitch(翻滚会让quad侧对镜头变斜线),
        // 改屏幕平面内自旋(Rz) — CS积分的roll速率即flake飘落打转, 恒面向相机。
        float caB=cos(roll),saB=sin(roll);
        rp=vec3(caB*mpos.x-saB*mpos.y, saB*mpos.x+caB*mpos.y, mpos.z);
        rn=vec3(0.0,0.0,1.0);
        rnr=rn;
        rtan=vec3(caB,saB,0.0);
        rbit=vec3(-saB,caB,0.0);
    } else {
        rp=mz*mx*mpos; rn=mz*mx*mnor; rnr=mz*mx*mnorTrue;
        rtan = mz*mx*vec3(1,0,0);
        rbit = mz*mx*vec3(0,1,0);
    }
    // === 昆虫heading: 从速度方向计算身体朝向 ===
    // 需求来源(消息#5518): 蝶/蜂/甲虫身体朝向飞行方向+头部45°朝上; 蜻蜓/豆娘身体与xz平面平行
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
        // === #1668: 朝向输入源 = CS持久化EMA方向(水平) + 原始vel(垂直, trust门控) ===
        // emaC/emaS: CS侧速度方向EMA(cos,sin) — 悬停时保持(冻结), 高速时=速度方向。
        // 编码: yawRaw=atan(-vx,-vz), emaC=cos(yawRaw), emaS=sin(yawRaw)
        //       → EMA方向角=atan(emaS,emaC); 单位水平前向=(-emaS,0,-emaC)
        float emaC = particleData[base+12];  // angVel.x 复用 = EMA cos
        float emaS = particleData[base+11];  // rotation.w 复用 = EMA sin
        float emaLen = length(vec2(emaC, emaS));
        float spdH = length(pVel.xz);
        // trust与CS同参: 悬停(<50px/s)=0, 巡航(>90px/s)=1
        float trust = smoothstep(50.0, 90.0, spdH);

        // yaw基准角: EMA方向(悬停冻结); 出生未建立EMA时退回原始速度方向+低速混合
        float yawTgt;
        if(emaLen > 0.01){
            yawTgt = atan(emaS, emaC);
        } else {
            vec3 fwd = pVel;
            float fwdLen3D = length(fwd);
            if(fwdLen3D < 1.0){
                float blend = fwdLen3D / 1.0;  // 0→默认方向(头朝-Z), 1→真实方向
                fwd = mix(vec3(0.0, 0.0, -1.0), fwd / max(fwdLen3D, 0.001), blend);
            }
            yawTgt = atan(-fwd.x, -fwd.z);
        }

        int isv = clamp(int(texIdxF_early) - 148, 0, 9);

        // 变换顺序: 先Pitch(局部俯仰)后Yaw(世界转向)!
        // 原因: Pitch绕X轴旋转YZ分量, 对头(0,0,-1)产生Y分量(头朝上);
        //       然后Yaw绕Y轴旋转XZ分量, 把头转到飞行水平方向.
        //       如果先Yaw后Pitch, yaw后头的Y/Z=0, Rx不再产生Y偏移→头部不会朝上!

        // Step1: Pitch — 绕X轴旋转, 抬高头部 (在yaw之前, 局部空间)
        // 头(0,0,-1)经Rx(θ): y'=sin(θ), z'=-cos(θ)
        // pitchH>0→y'>0→头朝上 ✓
        // #1668: velPitch乘trust — 悬停时pitch→0(身体水平, 真实蜻蜓悬停姿态),
        //        悬停vel.y微扰噪声不再引起俯仰抖动; 巡航时完整跟随垂直机动。
        float velPitch = atan(pVel.y, max(spdH, 0.001)) * trust;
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
        rp = vec3(rp.x, rpy_x, rpz_x);
        float rny_x = rn.y*pca - rn.z*psa;
        float rnz_x = rn.y*psa + rn.z*pca;
        rn = vec3(rn.x, rny_x, rnz_x);
        float rty_x = rtan.y*pca - rtan.z*psa;
        float rtz_x = rtan.y*psa + rtan.z*pca;
        rtan = vec3(rtan.x, rty_x, rtz_x);
        float rby_x = rbit.y*pca - rbit.z*psa;
        float rbz_x = rbit.y*psa + rbit.z*pca;
        rbit = vec3(rbit.x, rby_x, rbz_x);

        // Step2: Yaw — 绕Y轴旋转, 头对齐飞行水平方向 (在世界空间)
        // 头现在是(sin(pitchH), 0, -cos(pitchH)) (pitch后), Y不变
        // Ry(θ): x'=x*cos+z*sin, z'=-x*sin+z*cos
        // 验证: 向右飞(vel=(1,0,0))→yawTgt=-π/2→头x'方向=+X ✓
        //
        // #1668: 悬停自旋根治 — yaw不再逐帧直接=atan2(vel)!
        // 旧方案: yawH=atan(-fwd.x,-fwd.z), 悬停时vel为0~40px/s低频游走(方向缓变旋转)
        //         →朝向持续追踪游走方向 = 自旋。
        // 新方案: yawCur=CS持久化朝向(angVel.w, 见cs_physics #1668 v5状态机),
        //   高速(>90px/s)CS已EMA平滑追踪; 悬停(<50px/s)CS冻结朝向。
        //   yawTgt=EMA方向角(块首已算, 悬停冻结); VS端仅做轻度渲染微调:
        //   高速25%, 悬停0 — 渲染与物理状态一致且连续。
        float yawCur = particleData[base+15];  // angVel.w = CS持久化朝向
        yawCur = mod(yawCur + 3.14159265, 6.2831853) - 3.14159265;  // 归一化[-π,π]
        float alignBlend = trust * 0.25;  // 0~0.25: 悬停0, 高速0.25
        float dyaw = yawTgt - yawCur;
        dyaw = mod(dyaw + 3.14159265, 6.2831853) - 3.14159265;      // 最短弧
        float yawH = yawCur + dyaw * alignBlend;
        if(isv == 8 && uInsectDisplayMode > 0.5){
            yawH = 0.0;  // 展示: 头朝-Z(相机), 不随速度转向 — 翅膀左右对称展开
        }
        float yca = cos(yawH), ysa = sin(yawH);
        // Ry(yawH): x'=x*cos+z*sin, z'=-x*sin+z*cos
        float rpx_y = rp.x*yca + rp.z*ysa;
        float rpz_y = -rp.x*ysa + rp.z*yca;
        rp = vec3(rpx_y, rp.y, rpz_y);
        float rnx_y = rn.x*yca + rn.z*ysa;
        float rnz_y = -rn.x*ysa + rn.z*yca;
        rn = vec3(rnx_y, rn.y, rnz_y);
        float rtx_y = rtan.x*yca + rtan.z*ysa;
        float rtz_y = -rtan.x*ysa + rtan.z*yca;
        rtan = vec3(rtx_y, rtan.y, rtz_y);
        float rbx_y = rbit.x*yca + rbit.z*ysa;
        float rbz_y = -rbit.x*ysa + rbit.z*yca;
        rbit = vec3(rbx_y, rbit.y, rbz_y);
    }

    // === #1749 飞鸟真3D航向 (与鱼/昆虫同构): 头≡3D速度方向 ===
    // 语义: yaw(CS角度平滑, angVel.w)对齐水平速度 atan(-vx,-vz);
    //       pitch(本块从pVel.y算, trust门控)对齐垂直速度 → 头≡3D速度(构造性无倒飞)。
    // 视角滑条(camPitch)在Step3自然旋转mesh: 俯视看背/平视正侧影/仰视看腹,
    // 与鱼/昆虫渲染语义统一 — 鸟在3D空间的姿态随飞行方向真实变化。
    // 变换顺序: 先Pitch(局部俯仰)后Yaw(世界转向) — 与昆虫/鱼heading一致
    // (先Yaw后Pitch时yaw后头的Y/Z=0, Rx不再产生Y偏移→头部不会朝上)。
    if(type==5u){
        float emaC5 = particleData[base+12];  // angVel.x: yaw方向EMA cos (CS写)
        float emaS5 = particleData[base+11];  // rotation.w: yaw方向EMA sin (CS写)
        float emaLen5 = length(vec2(emaC5, emaS5));
        float spdH5 = length(pVel.xz);
        // 门限低于CS(20/45): CS已按巡航速度门控, VS只需"有可信速度"做pitch/微调
        float trust5 = smoothstep(20.0, 45.0, spdH5);
        float yawTgt5;
        if(emaLen5 > 0.01){
            yawTgt5 = atan(emaS5, emaC5);
        } else {
            // EMA未建立(出生首帧) → 原始速度方向 (iyv出生已对齐同公式)
            yawTgt5 = (spdH5 > 0.5) ? atan(-pVel.x, -pVel.z) : 0.0;
        }
        float yawCur5 = particleData[base+15];  // angVel.w: CS持久化航向
        yawCur5 = mod(yawCur5 + 3.14159265, 6.2831853) - 3.14159265;
        float dyaw5 = mod(yawTgt5 - yawCur5 + 3.14159265, 6.2831853) - 3.14159265;
        float yawH = yawCur5 + dyaw5 * (trust5 * 0.25);
        // Pitch: 俯仰跟垂直速度 (鸟可爬升/俯冲, 夹±60°防翻转)
        float pitchH5 = clamp(atan(pVel.y, max(spdH5, 0.001)) * trust5, -1.05, 1.05);
        // Step1: Pitch — 绕X轴(局部): 头(0,0,-1)经Rx(θ): y'=sinθ → pitchH>0头朝上
        float pca5 = cos(pitchH5), psa5 = sin(pitchH5);
        float rpy5 = rp.y*pca5 - rp.z*psa5;
        float rpz5 = rp.y*psa5 + rp.z*pca5;
        rp = vec3(rp.x, rpy5, rpz5);
        float rny5 = rn.y*pca5 - rn.z*psa5;
        float rnz5 = rn.y*psa5 + rn.z*pca5;
        rn = vec3(rn.x, rny5, rnz5);
        float rnyT5 = rnr.y*pca5 - rnr.z*psa5;
        float rnzT5 = rnr.y*psa5 + rnr.z*pca5;
        rnr = vec3(rnr.x, rnyT5, rnzT5);
        float rty5 = rtan.y*pca5 - rtan.z*psa5;
        float rtz5 = rtan.y*psa5 + rtan.z*pca5;
        rtan = vec3(rtan.x, rty5, rtz5);
        float rby5 = rbit.y*pca5 - rbit.z*psa5;
        float rbz5 = rbit.y*psa5 + rbit.z*pca5;
        rbit = vec3(rbit.x, rby5, rbz5);
        // Step2: Yaw — 绕Y轴(世界): 头对齐水平飞行方向
        // Ry(θ): x'=x*cos+z*sin, z'=-x*sin+z*cos; 头(0,0,-1)→(-sinθ,0,-cosθ)
        float yca5 = cos(yawH), ysa5 = sin(yawH);
        float rpx5 = rp.x*yca5 + rp.z*ysa5;
        float rpz5y = -rp.x*ysa5 + rp.z*yca5;
        rp = vec3(rpx5, rp.y, rpz5y);
        float rnx5 = rn.x*yca5 + rn.z*ysa5;
        float rnz5y = -rn.x*ysa5 + rn.z*yca5;
        rn = vec3(rnx5, rn.y, rnz5y);
        float rnxT5 = rnr.x*yca5 + rnr.z*ysa5;
        float rnzT5y = -rnr.x*ysa5 + rnr.z*yca5;
        rnr = vec3(rnxT5, rnr.y, rnzT5y);
        float rtx5 = rtan.x*yca5 + rtan.z*ysa5;
        float rtz5y = -rtan.x*ysa5 + rtan.z*yca5;
        rtan = vec3(rtx5, rtan.y, rtz5y);
        float rbx5 = rbit.x*yca5 + rbit.z*ysa5;
        float rbz5y = -rbit.x*ysa5 + rbit.z*yca5;
        rbit = vec3(rbx5, rbit.y, rbz5y);
    }

    // === #1699 鱼群heading: 头(-Z)对齐游动方向 — 与飞鸟同构EMA状态机 ===
    // CS写: rotation.w=EMA sin / angVel.x=EMA cos / angVel.w=当前yaw; 门限40/75
    if(type==6u){
        float emaCf = particleData[base+12];
        float emaSf = particleData[base+11];
        float emaLenF = length(vec2(emaCf, emaSf));
        float spdHf = length(pVel.xz);
        float trustF = smoothstep(40.0, 75.0, spdHf);
        float yawTgtF;
        if(emaLenF > 0.01){
            yawTgtF = atan(emaSf, emaCf);
        } else {
            vec3 fwdF = pVel;
            float fl3 = length(fwdF);
            if(fl3 < 1.0){
                float blendF = fl3;
                fwdF = mix(vec3(0.0, 0.0, -1.0), fwdF / max(fl3, 0.001), blendF);
            }
            yawTgtF = atan(-fwdF.x, -fwdF.z);
        }
        // Pitch: 鱼体基本水平, 仅随垂直速度微俯仰(±25°)
        float velPitchF = atan(pVel.y, max(spdHf, 0.001)) * trustF;
        float pitchHF = clamp(velPitchF, -0.44, 0.44);
        float pcaF = cos(pitchHF), psaF = sin(pitchHF);
        float rpy_xF = rp.y*pcaF - rp.z*psaF;
        float rpz_xF = rp.y*psaF + rp.z*pcaF;
        rp = vec3(rp.x, rpy_xF, rpz_xF);
        float rny_xF = rn.y*pcaF - rn.z*psaF;
        float rnz_xF = rn.y*psaF + rn.z*pcaF;
        rn = vec3(rn.x, rny_xF, rnz_xF);
        // #R9n45: 真实法线同步旋转 (heading pitch)
        float rnyT_xF = rnr.y*pcaF - rnr.z*psaF;
        float rnzT_xF = rnr.y*psaF + rnr.z*pcaF;
        rnr = vec3(rnr.x, rnyT_xF, rnzT_xF);

        // Banking roll: CS已算roll=转弯倾角; 此处仅应用(Rz在通用块已乘mz,mx)
        // Yaw: CS持久化朝向为主
        float yawCurF = particleData[base+15];
        yawCurF = mod(yawCurF + 3.14159265, 6.2831853) - 3.14159265;
        float alignBF = trustF * 0.25;
        float dyawF = yawTgtF - yawCurF;
        dyawF = mod(dyawF + 3.14159265, 6.2831853) - 3.14159265;
        float yawHF = yawCurF + dyawF * alignBF;
        float ycaF = cos(yawHF), ysaF = sin(yawHF);
        // #R9n63: 远侧眼剔除v2 — 眼quad法线局部(±1,0,0), 经yaw(ycaF,ysaF)+camPitch
        // (cca=cos(camPitchAng)≥0)旋转后z分量=∓ysaF*cca。相机在+Z侧(viewZ=cameraDist
        // -worldPos.z, FS"N.z<0=背面"同源印证) → z分量<0=背面朝相机=远侧眼。
        // 游向无关(任意yaw符号都正确)。远侧眼镜像到近侧对称位置(与近侧眼顶点重合:
        // 同UV同相位零撕裂, R9f已验证机制), 法线x同步翻转→与近侧眼完全一致。
        // |ysaF|<0.05死区: 正面对称视角双眼均在轮廓边缘, 不剔除。
        // (R17: 鱼回到原生屏幕坐标系, 本规则恢复生效)
        if(abs(ysaF) > 0.05 && muv.x > 5.5 && muv.x < 6.5 && ((rp.x > 0.0) == (ysaF > 0.0))){
            rp.x = -rp.x;
            rn.x = -rn.x;
            rnr.x = -rnr.x;
        }
        float rpx_yF = rp.x*ycaF + rp.z*ysaF;
        float rpz_yF = -rp.x*ysaF + rp.z*ycaF;
        rp = vec3(rpx_yF, rp.y, rpz_yF);
        float rnx_yF = rn.x*ycaF + rn.z*ysaF;
        float rnz_yF = -rn.x*ysaF + rn.z*ycaF;
        rn = vec3(rnx_yF, rn.y, rnz_yF);
        // #R9n45: 真实法线同步旋转 (heading yaw)
        float rnxT_yF = rnr.x*ycaF + rnr.z*ysaF;
        float rnzT_yF = -rnr.x*ysaF + rnr.z*ycaF;
        rnr = vec3(rnxT_yF, rnr.y, rnzT_yF);
        float rtx_yF = rtan.x*ycaF + rtan.z*ysaF;
        float rtz_yF = -rtan.x*ysaF + rtan.z*ycaF;
        rtan = vec3(rtx_yF, rtan.y, rtz_yF);
        float rbx_yF = rbit.x*ycaF + rbit.z*ysaF;
        float rbz_yF = -rbit.x*ysaF + rbit.z*ycaF;
        rbit = vec3(rbx_yF, rbit.y, rbz_yF);
    }

    // === 相机俯仰旋转(camPitch): 绕X轴旋转Y/Z ===
    // 需求来源: 视角参数(uViewAngle)控制俯视/平视/仰视 — camPitchAng在行3018-3027计算
    // 数据来源: camPitchAng(float, 0=平视, ±π/2=俯/仰视)
    // 原理: 绕X轴旋转矩阵 Rx(camPitchAng)作用于Y/Z分量:
    //   y' = y*cos - z*sin, z' = y*sin + z*cos
    //   新坐标系下(翅膀XZ平面, 法线+Y, 身体轴+Z):
    //   平视(0°): 不旋转 → 翅膀水平(XZ平面), 从侧面看到上下扇动
    //   俯视(+90°): +Y(翅法线)→+Z(朝相机), +Z(头)→-Y(朝下) → 看到背部展开面
    //   仰视(-90°): +Y(翅法线)→-Z(远离), +Z(头)→+Y(朝上) → 看到腹部
    // 正确性: rp/rn/rtan/rbit全部用同一旋转矩阵, 保持空间一致性
    // #1699R1: flake billboard 跳过camPitch — quad恒面向相机(俯/仰视角下仍正对镜头)
    if(!flakeBB){
        float cca=cos(camPitchAng), csa=sin(camPitchAng);
        // 位置
        float ry = rp.y*cca - rp.z*csa;
        float rz = rp.y*csa + rp.z*cca;
        rp = vec3(rp.x, ry, rz);
        // 法线
        float rny = rn.y*cca - rn.z*csa;
        float rnz = rn.y*csa + rn.z*cca;
        rn = vec3(rn.x, rny, rnz);
        // #R9n45: 真实法线同步旋转 (camPitch) — FS软件背面剔除用
        float rnyT = rnr.y*cca - rnr.z*csa;
        float rnzT = rnr.y*csa + rnr.z*cca;
        rnr = vec3(rnr.x, rnyT, rnzT);
        // 切线
        float t_y = rtan.y*cca - rtan.z*csa;
        float t_z = rtan.y*csa + rtan.z*cca;
        rtan = vec3(rtan.x, t_y, t_z);
        // 副切线
        float b_y = rbit.y*cca - rbit.z*csa;
        float b_z = rbit.y*csa + rbit.z*cca;
        rbit = vec3(rbit.x, b_y, b_z);
    }
    // #R9n63: 眼quad视图空间深度偏置 — 眼球贴附体表(凸出仅0.0044)后深度差不足以
    // 稳赢体表z-test(透视深度分辨率0.011@z_view60) → 旋转全部完成后对眼顶点直接
    // 向相机(+Z)推0.010: 屏幕XY完全不变(persp项0.15%可忽略), 任何yaw/俯仰都无
    // 轮廓凸起, 深度差0.0044+0.010=0.0144>0.011恒胜体表。实证0.0088量级即可稳定
    // 赢z-test(k=1.4渲染实锤眼球压体表之上)。
    // R17还原: 原生系鱼朝相机=+z(camPitch旋转后), 眼偏置回rp.z
    if(type==6u && muv.x > 5.5 && muv.x < 6.5) rp.z += 0.010;
    // R9n99m15: 全变换后rp dump (鲨变体3实例0, 全部展开顶点) — 渲染管线真值
    // m15c自诊断: [5903]=(texIdx,type,777标记) 判定到达/条件分量; [5902]=meshVerts原始d0
    if(uDbgDumpOn==1 && gl_InstanceID==0){
        dbgDump[5903] = vec4(texIdxF_early, float(type), 777.0, 1.0);
        if(type==6u && int(texIdxF_early)==67){   // R9n100m15b: 65(鲨已验spec)→67海豚体深83%缺失BODYDUMP
            dbgDump[gl_VertexID] = vec4(rp, 1.0);
            dbgDump[2952+gl_VertexID] = vec4(muv, texIdxF_early, 0.0);
        }
    }
    // 炫彩蝶展示模式(uInsectDisplayMode=1): mesh质心居中补偿, 正式飞行(0)不受影响
    // (头向上展平姿态下质心偏上偏右, 实测 mesh偏移 +0.28,+1.33)
    if(uInsectDisplayMode > 0.5 && type == 16u){
        int isvDisp = clamp(int(texIdxF_early) - 148, 0, 9);
        if(isvDisp == 8){
            rp.xy += vec2(0.28, 1.33);
        }
    }
    vNormalVS = rn;
    vNormalTrueVS = rnr;   // #R9n45: 真实几何法线(未被盘面钳制污染) — FS遮挡判定
    vTangentVS = rtan;
    vBitangentVS = rbit;
    vInitLife = initLife;
    vImpact = length(impactDir) > 0.01 ? normalize(impactDir) : vec2(0.0);
    vImpactStr = impactStr;
    // 体积粒子禁止随 Z 放大冲镜 (旧 depthF 会让靠近镜头的团块遮满屏)
    // #1699: t6鱼群改mesh实体, 从体积列表移除
    bool isVol=(type==7u||type==9u||type==10u||type==11u||type==12u||type==14u||type==15u);
    float dF=isVol ? 1.0 : (1.0+pos.z*0.001);
    float screenScale = uScreenSize.y / 1080.0;
    if(isVol) screenScale = mix(1.0, screenScale, 0.35);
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
        // v58烟雾: 统一按云雾基准补偿(ext=1.0), per-variant宽窄由volCloudCore scl控制
        // (旧公式ext=0.44时sizeMul=7.85→粒子3447px巨淡不可见; ext=1.35时反而小)
        // #1683: 對齊雲霧補償結構 2/(0.58*ext.x) — t12等軸ext=smkFat,
        // 物理側尺寸已按發射基准×1.35二次有界化 → 口徑與雲霧同構, 成本對齊。
        // ×(1.7/1.35): 满龄可见口径锚定「基准×1.7」(t11语义是基准×2)。
        // 固定位置烟雾10团垂直链堆叠在~300px范围内(升速42px/s×8s), quad寬
        // ~2900px时每像素5-6层×STEPS次raymarch → 25ms尖峰触发aq降级链
        // (阴影开关+特效档切换=用户看到的"每几秒闪现横条")。口径×0.85
        // → 峰值~15ms进入60fps预算, aq静止, 横条消失。视觉上烟团略收敛,
        // 与云雾同密度观感。
        sizeMul = (1.7 / (0.58 * max(volExtX, 0.1))) * (1.0 / 1.35);
    }
    if(type==14u) sizeMul = 0.345; // 原 1.15, 减小70%
    if(type==15u) sizeMul = 1.2;
    if(type==6u){
        // #1699R7(风主#8157): 物种现实体长比例 — 旧sizeMul=1.75/fullLenF全长归一化
        // 把10种鱼的模型len差异(0.30-0.94)完全抹除 → "大小差异微小完全不符合现实"
        // 新: 可见全长 = 1.75单位 × size × spScale[fsv]; size默认10(风主钦定),
        // spScale=现实体长(cm/4)^0.6幂压缩(真实375×不可显示, 0.6保留层级感):
        //   杂鱼4cm→1.00 / 锦鲤60→5.08 / 鲑90→6.47 / 鲨250→11.95 / 鳐180→9.81
        //   豚230→11.37 / 鲸1500→35.0 / 小群5→1.14 / 大群15→2.27 / 豚群230→11.37
        // size=10预期可见全长(px@1080p): 17.5/89/113/209/172/199/612/20/40/199
        // (旧群鱼0.62系数废除 — 小群成员=小鱼苗1.14已由spScale表达)
        int fsvS = clamp(int(texIdxF)-62, 0, 9);
        float spScale[10]=float[10](1.00,5.08,6.47,11.95,9.81,11.37,35.00,1.14,2.27,11.37);
        float fullLenF[10]=float[10](0.490,0.759,1.088,1.200,1.130,0.787,1.166,0.432,0.511,0.660); // #R9n45: fsv4=0.40×2.3同步len; R9n99m17: fsv3=0.90×(1+0.310×1.074)鲨尾回调, fsv4=0.40×2.82鞭尾加长(uLen 1.10+下垂0.22)
        sizeMul = (spScale[fsvS] * 1.75) / fullLenF[fsvS];
        float ageSecVS = (1.0 - vLifeRatio) * initLife;
        float remainSecVS = vLifeRatio * initLife;
        float birthScale = smoothstep(0.0, 0.66, ageSecVS);
        float deathScale = smoothstep(0.0, 0.66, remainSecVS);
        sizeMul *= mix(0.3, 1.0, birthScale * deathScale);
        // #1699R6: 鱼群独立"水波透视"参数(vfxE)已删除(风主#8039: 必须复用水波透视参数)
        // 水下透视(上小下大)改用 uRippleB.x = 水波emitter的透视vfxE (同一参数驱动背景折射
        // 透视与鱼群近大远小, 不再有独立滑条); 无水波折射(uRippleE.z<0.5)时无透视 →
        // 鱼群发射位置不在水面 = 无水波效果, 与需求"当且仅当水面范围的鱼"一致
        if(uRippleE.z > 0.5 && fishWaterF > 0.5){
            int emIdP = int(particleData[base+21]);
            if(emIdP >= 0 && emIdP < uEmitterWindCount){
            float perspStr = clamp(uRippleB.x, 0.0, 1.0) * 1.5;   // 水波透视0~1 → 原vfxE量程0~1.5
            if(perspStr > 0.01){
                // 水面线=发射器中心y (viewParams.z); 深度∝水面以下距离
                // (R17原生: pos.y=屏幕y与viewParams.z同轴)
                float waterYc = emitters[emIdP].viewParams.z;
                float ryS = max(abs(emitters[emIdP].sizeDir.y), 60.0);
                float depthFrac = clamp((waterYc - pos.y) / max(ryS * 1.1, 80.0), 0.0, 1.0);
                // 上小下大: 近水面小(远) → 深处大(近); 强度=kS
                float kS = perspStr / 1.5;
                sizeMul *= mix(mix(1.06, 0.66, kS),   // 水面
                               mix(1.12, 1.48, kS),   // 深处
                               depthFrac);
            }
            }
        }
    }
    if(type==8u){
        // #1699 雪雹陨: 家族尺寸 — 雪flake薄而宽×1.15 / 冰雹0.55基准(可见半径≈0.42×
        // param×0.55≈37px@1080p) / #1699R3c 陨石1.15+大石感 (需求语义: 陨石≫冰雹,
        // 旧0.85让陨石视觉比flake六芒星还小 → 风主#8090"形态无本质差异"抱怨之一)
        int hv=clamp(int(texIdxF)-82,0,9);
        float baseMul;
        if(hv<=3)     baseMul = 1.15 * mix(0.85, 1.10, clamp(fract(seed*0.037),0.0,1.0));
        else if(hv<=5) baseMul = 0.55 * ((hv==5) ? 1.12 : 1.00);
        else          baseMul = 1.15 + 0.05*float(hv-6);
        if(hv==4){
            float rndSz = fract(sin(seed*0.0521)*43758.5453);
            baseMul *= mix(0.70, 1.45, rndSz);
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
        sizeMul *= mix(0.3, 1.0, fadeScale);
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
        // #1683: 烟雾 cap 2500→1600 — 固定位置烟雾10团垂直链完全重叠,
        // 满龄size=基准307×1.35(物理生长)×2.559(VS补偿)=1060 → quad宽4700px;
        // 超出屏幕的quad区域raymarch后alpha≈0无视觉贡献(密度场有效半径0.92
        // 在盒内, 屏外部分纯浪费填充率)。1600=4K屏高, 覆盖最大可见需求。
        else if(type==12u) cap=1600.0;
        else if(type==15u) cap=130.0;
        else if(type==14u) cap=26.0; // 原 88, 减小70%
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
        // v3: 1.8→1.4 (风主: 溢出太多需减半)
        vec3 rpHalo = rp;
        // #1699 鱼群水波透视扭曲: vfxB(默认0.55)=扭曲幅度
        // 视作水体折射抖动 — 空间正弦横向+纵向位移(随速度频率加快), 只作用鱼
        if(uHaloPass == 1 && type == 16u){
            int isvH = clamp(int(texIdxF) - 148, 0, 9);
            if(isvH >= 8){
                // 只放大翅膀(X/Y平面), 不放大Z避免前后穿透
                rpHalo.xy *= 1.4;
                rpHalo.z *= 0.9;
            }
        }
        // #1709 鱼群水波折射物理化: 删除旧"透视扭曲vfxB正弦位移"假扭曲 —
        // 无脑正弦变形与水波高度场无关(风主#8090点名的假vfx); 真折射保留下方
        // mode4高度场梯度分支(与ps_render背景完全同源, 仅mode4固定位置水面鱼)
        if(false){}
        // 世界空间顶点: 粒子位置 + mesh偏移 * size
        // (R17: 鱼原生屏幕坐标 pos.xy=屏幕/z=纵深, 与其他类型同一投影路径)
        vec3 worldPos = vec3(pos.x + rpHalo.x * size * screenScale,
                             pos.y + rpHalo.y * size * screenScale,
                             pos.z + rpHalo.z * size * screenScale);
        float orthoMul = 1.0 + uTestOrtho * 14.0;  // R9n69q: 门控正交化(相机/焦距同步放大, 鱼大小不变透视压平)
        float cameraDist = uScreenSize.y * 2.0 * orthoMul;  // 相机距离(像素) — 较近以增强Z方向透视感
        float focalLen   = uScreenSize.y * 2.0 * orthoMul;  // 焦距(像素)
        // 视图空间Z (正值=在相机前方, 负值=在相机后方应被裁剪)
        float viewZ = cameraDist - worldPos.z;
        // 接近镜头淡出: viewZ太小时(靠近相机)平滑淡出, 避免突然消失
        // R9n99m6: type6鱼禁用nearFade(0x100折射验收on=0px全黑根因=vNearFade归零,
        //          fish特写viewZ波动被smoothstep边缘吞掉; 鱼是屏内受控实体无贴脸语义)
        vNearFade = smoothstep(cameraDist * 0.05, cameraDist * 0.15, viewZ);
        if(type == 6u) vNearFade = 1.0;
        viewZ = max(viewZ, cameraDist * 0.08);  // 防止除零和透视反转
        // 视图空间位置 (供FS dFdx/dFdy计算真实面法线和透视校正)
        vec3 viewPos = vec3(worldPos.x, worldPos.y, viewZ);
        vLocalPos = viewPos;
        // 透视除法: 屏幕坐标 = 世界XY × (焦距/深度)
        float persp = focalLen / viewZ;
        vec2 screenPos = worldPos.xy * persp;
        // ── #1699R6h9 鱼群水波折射 (GL自有水波sim直采) ──
        // 背景: dx11ripples 以 perturbance*∇h 偏移采样位置(内容随波位移);
        // 鱼每顶点采样同一GL波场 → 顶点间折射梯度不同 → 鱼随波变形, 与背景折射同源
        // (含透视上弱下强+高度衰减+#1652风生微波, 波形与DX侧非逐波同步但事件同源)。
        // #1699R6: 门控=水面鱼标志(CPU按发射器锚点×水面线框mask/图片范围判定) —
        // 风主#8110: 只有发射位置在水面线框范围内才有折射! 非水面鱼零折射。
        if(uRippleE.z > 0.5 && type == 6u){
            int emIdRf = int(particleData[base+21]);
            if(emIdRf >= 0 && emIdRf < uEmitterWindCount){
                if(emitters[emIdRf].viewParams.y > 0.5){
                    // sim域=全FBO [0,1]² (gl_FragCoord域, v向上): screenPos是中心化px
                    // (x∈[-W/2,+W/2], y向上, 原点=屏心) → 直接归一化, 无翻转无矩形换算
                    vec2 hfUV = (screenPos + uScreenSize * 0.5) / max(uScreenSize, vec2(1.0));
                    // 容差越界: 边缘鱼顶点钳位采样(单鱼跨边仍受波), 远离才整体跳过
                    if(all(greaterThan(hfUV, vec2(-0.12))) && all(lessThan(hfUV, vec2(1.12)))){
                        float pRf = clamp(uRippleB.x, 0.0, 1.0);
                        // 大步长(0.018UV)对称差分求∇h — 波场缓变, 小步长会撕碎鱼面;
                        // Snell小角: 视线过波面偏折 ∝ -∇h (系数并入perturbance)
                        float stR = 0.018;
                        vec2 dUx = vec2(stR, 0.0);
                        vec2 dUy = vec2(0.0, stR);
                        vec2 hfC = clamp(hfUV, vec2(0.02), vec2(0.98));
                        vec2 clRf = vec2(0.002, 0.998);
                        float hX1 = texture(uRippleHF, clamp(hfC + dUx, clRf, clRf)).r;
                        float hX0 = texture(uRippleHF, clamp(hfC - dUx, clRf, clRf)).r;
                        float hY1 = texture(uRippleHF, clamp(hfC + dUy, clRf, clRf)).r;
                        float hY0 = texture(uRippleHF, clamp(hfC - dUy, clRf, clRf)).r;
                        vec2 offset = -vec2(hX1 - hX0, hY1 - hY0) * 1.4;  // 视线向坡度下坡偏折
                        // R12(A3): 删per-vertex风噪windRippleOffset(全频毛细波顶点欠采样混叠)
                        // R14(风主"完全看不出扭曲变形"根治): ①修复R12e双乘pert bug —
                        //   旧offset封顶0.0012/0.002后再×pert(生产0.03)→实际位移仅
                        //   0.06-0.23px=完全不可见(R12e注释"0.002×3840≈7px"漏算pert因子);
                        // ②接入风浪涌浪低通版windSwellOffset(背景ps_render同源: 满风
                        //   slope~0.87, 与背景50px扭曲同级) — 平静sim(无雨滴/鼠标扰动)时
                        //   鱼折射不再≡0, 与背景波光粼粼同步
                        // R15(风主"折射方向和水波完全不同方向"根治): windRipple语义域=
                        // 图片UV(+v=下, dx11ripples同源), hfUV=GL域(+y=上) → 喂函数前
                        // y翻转, 输出offset.y再翻回 — 否则波纹方向上下镜像(与背景水波
                        // 传播方向相反实锤)
                        vec3 swellRf = windSwellOffset(vec2(hfUV.x, 1.0 - hfUV.y),
                                                       vec3(uRippleC.xy, uRippleC.z), uRippleD);
                        offset += vec2(swellRf.x, -swellRf.y);
                        // 统一×pert(折射幅度滑条控制强度, 与背景iuv2=iuv+off×pert同语义)
                        offset *= uRippleB.y;
                        // 透视: 触发点越高折射越弱 (hfUV.y向上: 顶=1 → 1-hfUV.y=顶部0底部1)
                        offset *= mix(1.0, mix(0.30, 1.25, 1.0 - hfUV.y), pRf);
                        // 高度衰减 (底部全量, 顶部按pRf衰减)
                        offset *= max(1.0 - pRf * hfUV.y, 0.1);
                        // R14封顶0.0035最终UV≈7px@1080p/13px@4K (R12b/e实践验证的安全量级;
                        // 旧0.03@4K=同心弧阶梯撕裂, 0.0035=轮廓平滑弯扭上限; 图案级扭曲
                        // 全权由FS per-pixel承担 — 无撕裂风险)
                        float offTot = length(offset);
                        if(offTot > 0.0035) offset *= 0.0035 / offTot;
                        // ps_render语义: 输出像素p采样 iuv2 = iuv + offset*pert
                        // → 内容从源位置q移到显示位置 p = q - offset*pert (负号, 跟随背景内容位移)
                        screenPos -= offset * uScreenSize;
                    }
                }
            }
        }
        // NDC深度: 映射viewZ到[0,1], 用于深度排序
        float depthNDC = clamp(1.0 - viewZ / (cameraDist * 2.0), 0.0, 0.99);
        gl_Position = vec4(screenPos / (uScreenSize * 0.5), depthNDC * 2.0 - 1.0, 1.0);
    } else {
    // === 体积粒子: raymarch投影 (保持旧逻辑) ===
    vNearFade = 1.0;  // 体积粒子不做接近镜头淡出
    float perspStrength = 0.05;
    float worldZPersp = pos.z * 0.0005f;
    float perspFactor = 1.0 / (1.0 + worldZPersp + rp.z * perspStrength);
    vec2 sp2 = pos.xy + rp.xy * size * dF * perspFactor * screenScale;
    float meshZContrib = rp.z * size * 0.08;
    float depthNDC=clamp((pos.z + meshZContrib)*0.0005,0.0,0.99);
    gl_Position=vec4(sp2/(uScreenSize*0.5),depthNDC*2.0-1.0,1.0);
    }
vUV=muv; vTexIdx=int(particleData[base+17]);
 float hue=particleData[base+18],lit=particleData[base+19];
float alpha=particleData[base+20];
// hue<0: 随机模型 → 贴图经典色 (禁止 (-1,1,1) 伪青蓝)
if(hue < 0.0){
vAtlasColor=1;
// 风主钦定: 炫彩蝶(isv==8, vTexIdx==156)默认初始颜色 = 紫色 C834F5
// (meshClassicRGB(16) 是通用昆虫蓝, 不适合炫彩蝶; 小精灵isv9默认走纹理黄色)
if(type==16u && vTexIdx==156){
    vColor=vec4(200.0/255.0, 52.0/255.0, 245.0/255.0, alpha);
}else{
    vColor=vec4(meshClassicRGB(type),alpha);
}
}else{
vAtlasColor=0;
// typeColor.z 编码: 整数部分=hue, 小数部分=saturation override
float satOverride = fract(hue);
hue = floor(hue);
float sat=0.8;
if(type==0u)sat=0.7;else if(type==1u)sat=0.8;else if(type==2u)sat=0.22;
else if(type==3u)sat=0.12;else if(type==4u)sat=0.95;else if(type==5u)sat=0.95;
else if(type==6u)sat=0.0;else if(type==7u)sat=0.04;else if(type==8u)sat=0.03;
else if(type==9u)sat=0.85;else if(type==10u)sat=0.95;else if(type==11u)sat=0.04;
else if(type==12u)sat=0.08;else if(type==13u)sat=0.95;
 else if(type==14u||type==15u)sat=0.45;
 else if(type==16u)sat=0.80;
 if(satOverride > 0.001) sat = satOverride;
 // 云雾: L=1 时 HSL 无色相; 有饱和度时压低 L 让自定义色可见
 float litUse=lit;
 if((type==11u||type==12u) && sat>0.04) litUse=min(lit, 0.78);
 vColor=vec4(hsl2rgb(mod(hue,360.0)/360.0,litUse,sat)*(1.0+litUse*0.35),alpha);
}
// v40: 方向光照 — #1699R6 per-emitter lightParams (roll°,pitch°,strength)
// 全类型按粒子归属emitter读取(vEmLight, main开头已填) — per-type表仅无归属回退
// 默认(0,0,1)→ L=normalize(0.3,0.4,0.8) 保持原始look
{
    vec4 lightParams = vEmLight;
    float rollRad  = radians(lightParams.x);
    float pitchRad = radians(lightParams.y);
    float lStr     = clamp(lightParams.z, 0.0, 2.0);
    vec3 Lbase = vec3(0.3, 0.4, 0.8);
    float cr = cos(rollRad), sr = sin(rollRad);
    vec3 Lr = vec3(cr*Lbase.x - sr*Lbase.y, sr*Lbase.x + cr*Lbase.y, Lbase.z);
    float cp = cos(pitchRad), sp = sin(pitchRad);
    vec3 L = normalize(vec3(Lr.x, Lr.y*cp - Lr.z*sp, Lr.y*sp + Lr.z*cp));
    // 光照强度: 0=几乎纯黑(0.08环境光), 1=默认(0.30环境+0.70方向), 2=强光
    float ambient = mix(0.08, 0.30, clamp(lStr, 0.0, 1.0));
    float dirAmt = lStr * 0.70;
    // #1699R6 双面光照(two-sided): 鱼类mesh软法线在绕序下整体朝内 →
    // 背面片(法线z<0)翻转后受光, 封闭体正面无影响, 双面渲染的鳍板/背面片光向正确
    vec3 rnLit = (rn.z < 0.0) ? -rn : rn;
    vLight = ambient + max(0.0, dot(rnLit, L)) * dirAmt;
}
// vRim: 掠射角因子 — 供FS各向异性和复眼高光使用
// 需求来源: 各向异性需要掠射角信息; 复眼需要边缘高光
// 数据来源: rn(VS中已含flap+roll/pitch+camPitch旋转的法线), V=(0,0,1)(视线方向)
// 原理: 法线正对相机(法线z≈1)→dot≈1→rim≈0(正面无散射);
//       法线侧对相机(法线z≈0)→dot≈0→rim≈1(掠射角散射强)
// 正确性: rn已含camPitch旋转 → 平视时翅法线≈(0,0,1)→rim≈0;
//         俯视时camPitch把翅法线旋转→z减小→rim增大 → 掠射角散射增强 ✓
vRim=pow(1.0-max(0.0,dot(rn,vec3(0,0,1))),2.0);
// v41: 各向异性改用屏幕空间面法线, 不再需要VS传法线
// vNormal = rn; // (removed)
 vGlow=0.0;
 if(type==4u)vGlow=1.0;else if(type==9u)vGlow=0.0;
 else if(type==10u)vGlow=0.0;else if(type==13u)vGlow=0.0;
 // 昆虫: vfxB控制所有种类发光强度. 虚幻种类(isv>=8)默认1.0, 其他种类默认0
 else if(type==16u){
   int isv=clamp(int(texIdxF)-148,0,9);
    float userGlow = clamp(emVfx.y, 0.0, 1.5); // #1667: per-emitter发光(多昆虫发射器不再互串)
   if(userGlow > 0.001) vGlow = userGlow;  // 用户设置了发光强度 → 所有种类都发光
   else if(isv >= 8) vGlow = 1.0;          // 无设置时, 仅虚幻种类默认发光
 }
 // DEBUG-SIL-FISH: 已禁用(判决完成: draw链可达) — 保留 NAN-GUARD 作精确定位
 vType=type;
 // === 闪烁: 只对发光类型生效 ===
 float blinkFreq=0.0;
  if(type==4u)blinkFreq=(vTexIdx==47)?1.2:3.0; // #7926: 萤火虫(slot47)慢闪
 else if(type==9u)blinkFreq=3.5; // 轻闪, 禁止整段灭灯
 // Fire: 体积噪声自带闪烁, 禁止硬 blink 导致狂闪/验收抓黑帧
 else if(type==13u)blinkFreq=4.0;
 if(blinkFreq>0.5){
 float phase=fract(sin(seed*0.013)*43758.5453)*6.2831853;
 float bt=uTime*6.2831853;
 float blinkRaw=sin(blinkFreq*bt+phase)*0.6+sin(blinkFreq*2.7*bt+phase*1.3)*0.4;
 vBlink=0.3+0.7*(0.5+0.5*blinkRaw);
 }else{
 vBlink=1.0;
 }
}
