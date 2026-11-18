// ============================================================================
// fs_scene_mesh.hlsl — 通用GPU场景渲染 FS (#1876 纯GPU渲染架构, DX11译自
// glsl/scene/fs_scene_mesh.glsl)
//
// PBR着色核心 = hlsl/common/pbr_core.hlsl (与粒子系统鱼群/昆虫
// fs_particle_mesh 单一事实源共享) — 观感与 #1873 CPU光栅 pbrShadeFbx 逐项
// 同构 (fish.png验收):
//   wrap双面漫反射 + 环境光黑图兜底0.30 + GGX双叶高光(窄roughness+宽0.75)
//   + Schlick/Smith + 各向异性HSV结构色掠射角色相偏移 + 解析值噪声法线贴图
//   (仅高光) + 水下波纹UV扰动开关
// 输出: 预乘alpha (pass0/1=(rgb,1)不透明; pass2=(rgb·a, a)软alpha over)
// pass: 0=不透明 1=透明批不透明texel(cutoff discard, a<1丢弃) 2=透明软alpha
//
// ---- 场景域绑定表 (gpu_scene_dx11.cpp 与本文件同步维护) ----
//   t4  = MatParamBuf StructuredBuffer<float4> 2/材质 [baseColor][roughness,texIdx,-,-]
//   t32 = uTex Texture2D 材质贴图(白色1x1兜底)
//   t45 = uEnvRad TextureCube 天空辐射IBL (pbr_core声明; model_ibl bake)
//   t46 = uShadowMap Texture2D 1024²方向光深度 (pbr_core声明; R32F)
//   s0  = 采样器: C++按uvWrapU/uvWrapV绑定4个静态对象之一
//        (wrap,wrap)|(wrap,mirror)|(mirror,wrap)|(mirror,mirror), 全trilinear
//   s1  = uSmpPoint 点采样(阴影图PCF)
//   b0/b1 = 与vs_scene_mesh.hlsl共用 (帧常量/子网格绘制常量)
// 等价C++ struct: gpu_scene_dx11.cpp SceneFrameCB/SceneDrawCB (逐字段一致)
// ============================================================================
#include "hlsl/common/pbr_core.hlsl"

StructuredBuffer<float4> matParams : register(t4); // 2/材质

Texture2D    uTex : register(t32);
SamplerState uSmp : register(s0);
// #2566: 阴影图PCF专用点采样(深度值禁双线性插值)
SamplerState uSmpPoint : register(s1);

cbuffer SceneFrameCB : register(b0) {
    float4x4 uVP;
    float3   uCamDir;      // 视线方向(帧常数 = normalize(target-eye), CPU同款)
    float    _cb0Pad0;
    float4   uLight;       // [lightRoll°, lightPitch°, lightStr, envAmbientCoef]
    float3   uEnv;         // 全局环境光颜色(图片平均色)
    float    _cb0Pad1;
    float4   uAniso;       // [anisoR, anisoG, anisoB, anisoStrength]
    float4   uNorm;        // [useNormalMap, normalStrength, normalFreq, specScale]
    float4   uPbr2;        // [metallic, alphaCutoff, rippleOn, rippleAmp]
    float4   uPbr3;        // [rippleScale, uvWrapU, uvWrapV, instanceMode(1=粒子实例)]
    // ---- #2566 IBL+阴影 (SceneFrameCB 176→256B; gpu_scene_dx11.cpp镜像) ----
    float4   uLightVP0;    // 光空间VP矩阵行0 (行主序; uPass=3深度pass/FS投影共用)
    float4   uLightVP1;    // 行1
    float4   uLightVP2;    // 行2
    float4   uLightVP3;    // 行3
    float4   uIbl;         // [iblOn, iblStrength, shadowOn, shadowStrength]
};

cbuffer SceneDrawCB : register(b1) {
    int    uSubVertOff;
    int    uSubMatIdx;     // 本子网格材质索引 (VS/FS同声明链接)
    int    uPass;          // 0=不透明 1=透明硬texel 2=透明软alpha
    int    uMatrixCount;   // 蒙皮矩阵行数(VS guard用; FS不读 — 布局同步#2517)
    float4 uMatBase;       // baseColor rgba
    float4 uMatRp;         // [roughness, texFlag(1=有贴图texel直出), alphaMode(0无/1BLEND/2MASK), maskCutoff]
};

struct PsIn {
    float3 vWorld : TEXCOORD0;
    float3 vNrm   : TEXCOORD1;
    float2 vUV    : TEXCOORD2;
    // ---- 粒子实例模式per-instance参数 (查看器路径VS不写, FS不读) ----
    nointerpolation float4 iLight : TEXCOORD3;   // [roll°,pitch°,str,ambCoef]
    nointerpolation float4 iAniso : TEXCOORD4;   // [R,G,B,strength]
    nointerpolation float4 iNormP : TEXCOORD5;   // [nmOn, nmStrength, -, -]
    nointerpolation float4 iColor : TEXCOORD6;   // rgb=自定义色 w=1启用(0=本色)
    nointerpolation float3 iLdir  : TEXCOORD7;   // 视空间光源方向(单位)
    nointerpolation float  iAlpha : TEXCOORD8;   // 实例alpha(含出生/消亡淡出)
    float4 pos    : SV_POSITION;
};

// ============================================================================
// 解析值噪声梯度法线 (与CPU fbxValueNoise 逐项同构 — seed=7)
// ============================================================================
float vnoiseHash(float2 cell, float s){
    uint xi = (uint)(int)floor(cell.x);
    uint yi = (uint)(int)floor(cell.y);
    uint su = (uint)s;
    uint h = xi * 374761393u + yi * 668265263u + su * 1274126177u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return float((h ^ (h >> 16)) & 0xFFFFFFu) * (1.0 / 16777216.0);
}
float vnoise2(float2 p, float s){
    float2 xi = floor(p);
    float2 xf = p - xi;
    float2 u = xf * xf * (3.0 - 2.0 * xf);
    // (GL原文另有冗余v=smoothstep赋值, 未参与结果 — 译版省略)
    float a = vnoiseHash(xi, s);
    float b = vnoiseHash(xi + float2(1.0, 0.0), s);
    float c = vnoiseHash(xi + float2(0.0, 1.0), s);
    float d = vnoiseHash(xi + float2(1.0, 1.0), s);
    return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y);
}

// ---- 光源方向 (方向光物理语义 #2319风主令: roll=水平方位角度 0=模型正面
// +z(默认视点方位), pitch=相对水平面仰角 0=水平光 90=天顶; y-up; 全域无零
// 向量)。历史#8865插值基公式无法表达正面+俯角60度且无存量调用方, 直改。----
float3 sceneLightDir(){
    float rr = radians(uLight.x);
    float pr = radians(uLight.y);
    return float3(sin(rr) * cos(pr), sin(pr), cos(rr) * cos(pr));
}

void PSMain(PsIn i, out float4 oCol : SV_Target0){
    // ---- 粒子实例模式 (#2772): per-instance参数覆盖帧常量 ----
    const bool inst = (uPbr3.w > 0.5);

    // ---- 材质参数 (StructuredBuffer直取; 索引越界兜底draw端常量) ----
    // 布局: matParams[mi*2+0]=baseColor, matParams[mi*2+1]=[roughness,texIdx,-,-]
    int mi = uSubMatIdx;
    float4 mBase = uMatBase;
    float roughness = uMatRp.x;
    float texFlag = uMatRp.y;                 // 1=有贴图(texel直出覆盖diffuse)
    uint matVec4Count = 0; uint matStride = 0;
    matParams.GetDimensions(matVec4Count, matStride);
    if (mi >= 0 && mi < (int)(matVec4Count >> 1)) { // matVec4Count恒偶(2/材质): >>1 ≡ GL length()/2
        mBase = matParams[mi * 2 + 0];
        float4 rp = matParams[mi * 2 + 1];
        roughness = rp.x;
        texFlag = step(0.0, rp.y);            // texIdx>=0 → 有贴图
    }
    roughness = clamp(roughness, 0.02, 1.0);

    // ---- 贴图采样 (trilinear; UV寻址由draw端wrap参数控制) ----
    float2 uv = i.vUV;
    float rippleOn = uPbr2.z;
    if (rippleOn > 0.5) {
        // #1873 水下波纹UV扰动 (与CPU光栅逐项同构)
        float rs = uPbr3.x;
        float wu = sin((uv.x * rs + uv.y * rs * 0.7) * 6.2831853 + rs);
        float wv = cos((uv.y * rs * 1.3 - uv.x * rs * 0.6) * 6.2831853);
        uv += float2(wu, wv) * uPbr2.w * 0.02;
    }
    float2 uvFinal = uv;
    // glTF BLEND毛壳材质(uMatRp.z==1): 最小LOD钳制=图集等效分辨率 —
    // 旧查看器(粒子管线)把全部模型贴图box-filter进256²图集后恒定LOD0采样:
    // 毛缕贴图细发丝在图集分辨率下已平均成连续alpha覆盖, 全距离恒密实毛茸。
    // gpu_scene直渲用原生分辨率+mip链: 近看LOD0采样原始texel→发丝间隙
    // alpha=0→壳面镂空(近看穿模), 远看mip平均→密实=距离翻转。
    // uMatRp.w=minLOD=log2(maxDim/256)(4096²→4), 与图集观感逐像素等价。
    float4 texel;
    if (uMatRp.z > 0.5 && uMatRp.z < 1.5) {
        float lod = uTex.CalculateLevelOfDetail(uSmp, uvFinal);
        texel = uTex.SampleLevel(uSmp, uvFinal, max(lod, uMatRp.w));
    } else {
        texel = uTex.Sample(uSmp, uvFinal);
    }
    // CPU pbrShadeFbx 同构: 有贴图 → base=texel.rgb(不乘材质色, 3DMax语义);
    // 无贴图 → base=材质baseColor (顶点色缺省白不参与)
    float3 baseColor = lerp(mBase.rgb, texel.rgb, texFlag);
    float alpha = mBase.a;
    if (texFlag > 0.5) alpha *= texel.a;
    // 实例模式自定义色染色(fs_particle_mesh同公式: 保持贴图明暗结构)
    if (inst && i.iColor.w > 0.5) {
        float texLum = dot(texel.rgb, float3(0.299, 0.587, 0.114));
        float3 tinted = i.iColor.rgb * (0.25 + texLum * 0.75);
        baseColor = lerp(tinted, texel.rgb * i.iColor.rgb * 1.8, 0.25);
    }
    if (inst) alpha *= i.iAlpha;

    // ---- alpha档: 零discard纯alpha-blend(风主令) ----
    if (uPass == 1 && alpha < 0.996) {
        discard; // 透明批软texel → pass2混合(路由非丢弃, 同帧必画)
    }
    // (pass2 任意软texel到此真alpha预乘混合; a>=0.996已在pass1画过 —
    //  pass2再画一遍over(a≈1)结果等价不透明, 无害)

    // ---- 法线/切线基 (世界空间; 双面翻转; 实例模式uCamDir=(0,0,1)同构) ----
    float3 N = normalize(i.vNrm);
    if (dot(N, uCamDir) < 0.0) N = -N;
    float3 T;
    if (abs(N.x) < 0.7) T = normalize(float3(0.0, -N.z, N.y));
    else                T = normalize(float3(-N.z, 0.0, N.x));
    float3 B = cross(N, T);

    // ---- 法线贴图扰动 (解析值噪声梯度 — 仅高光; 与CPU同构) ----
    // 实例模式强度/开关来自per-instance发射器(粒子UI法线贴图参数对齐)
    float3 Nspec = float3(-100.0, -100.0, -100.0);
    float nmOn = inst ? i.iNormP.x : uNorm.x;
    float nStr = inst ? i.iNormP.y : uNorm.y;
    nStr = (nmOn > 0.5) ? nStr : 0.0;
    if (nStr > 0.001) {
        float fs = uNorm.z * 0.125;
        float2 nUv = uv * fs;
        float e = 0.06;
        float h0 = vnoise2(nUv, 7.0);
        float dhdx = clamp((vnoise2(nUv + float2(e, 0.0), 7.0) - h0) / e, -2.0, 2.0);
        float dhdy = clamp((vnoise2(nUv + float2(0.0, e), 7.0) - h0) / e, -2.0, 2.0);
        Nspec = N + (T * dhdx + B * dhdy) * (nStr * 0.8);
    }

    // ---- 光源方向: 实例模式=VS重建的视空间方向(per-instance);
    //      查看器=世界空间roll/pitch球坐标 ----
    float3 L = inst ? i.iLdir : sceneLightDir();
    float lStr = inst ? i.iLight.z : uLight.z;
    float ambCoef = inst ? i.iLight.w : uLight.w;
    float4 aniso = inst ? i.iAniso : uAniso;

    // ---- 共享PBR核心 (与粒子系统单一事实源) ----
    PbrCoreCtx C;
    C.N = N;
    C.V = uCamDir;
    C.L = L;
    C.lStr = lStr;
    C.envAmbient = uEnv;
    C.ambCoef = ambCoef;
    C.aniso = aniso;
    C.useNormalMap = nmOn;
    C.normalStrength = nStr;
    C.roughness = roughness;
    C.metallic = uPbr2.x;
    C.specScale = uNorm.w;
    // #2566 阴影: 世界位→光空间→PCF 5-tap (shadowOn=0时shadowMul=1逐位旧观感)
    float shadowMul = 1.0;
    if (uIbl.z > 0.5) {
        float4x4 svp = float4x4(uLightVP0, uLightVP1, uLightVP2, uLightVP3);
        float3 luvz = mul(svp, float4(i.vWorld, 1.0)).xyz;
        shadowMul = pbrShadowFactor(luvz, saturate(dot(N, L)), uIbl.w,
                                    float2(1.0 / 1024.0, 1.0 / 1024.0),
                                    uSmpPoint);
    }
    C.shadowMul = shadowMul;
    // #2566 IBL: 天空cubemap环境镜面+辐照度 (世界空间直采, 无视空间翻转);
    // 实例模式=粒子视空间(+Z朝相机)→天空世界系翻Z(pbrShadeMesh同构)
    C.iblCtl = float4(uIbl.x > 0.5 ? 1.0 : 0.0, uIbl.y, inst ? 1.0 : 0.0, 0.0);
    float3 rgb = pbrShadeCore(baseColor, Nspec, C, uSmp);

    // ---- 预乘输出 (风主令#12536: 全pass真alpha-blend — pass0/1写深混合,
    //      硬texel a≈1≈不透明语义连续, 软texel刚毛/毛缕羽状) ----
    oCol = float4(rgb * alpha, alpha);
}
