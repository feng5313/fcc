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
// 输出: 预乘alpha (pass0/1=(rgb,1)不透明; pass2=(rgb·a, a)软alpha over+写深)
// pass: 0=不透明批cutout(过cutoff即不透明画) 1=透明批硬texel(a≥0.996写深)
//       2=透明批混合+写深(a∈[cutoff,0.996) 预乘over) 3=阴影深度pass(VS专用)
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
    float4   uPbr3;        // [rippleScale, uvWrapU, uvWrapV, -]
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
    float4 uMatRp;         // [roughness, texFlag(1=有贴图texel直出), alphaBlend声明, -]
};

struct PsIn {
    float3 vWorld : TEXCOORD0;
    float3 vNrm   : TEXCOORD1;
    float2 vUV    : TEXCOORD2;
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
    float4 texel = uTex.Sample(uSmp, uv);
    // CPU pbrShadeFbx 同构: 有贴图 → base=texel.rgb(不乘材质色, 3DMax语义);
    // 无贴图 → base=材质baseColor (顶点色缺省白不参与)
    float3 baseColor = lerp(mBase.rgb, texel.rgb, texFlag);
    float alpha = mBase.a;
    if (texFlag > 0.5) alpha *= texel.a;

    // ---- alpha档 ----
    // #2644v4: 透明批=预乘over混合+写深度(毛发/植被/镂空壳体行业标准做法)。
    //   pass0=不透明批cutout(过cutoff即不透明画, 兜底无声明alpha贴图素材)
    //   pass1=透明批硬texel(a≥0.996 不透明写深)
    //   pass2=透明批其余(a∈[丢线,0.996) 预乘over混合+写深度):
    //     BLEND声明材质(uMatRp.z=1): 丢线=0.004仅剔全透明 — glTF BLEND语义
    //     无cutoff; 写深使壳面几何实心(资产UV落透明区/放大插值中间alpha不再
    //     透壳=穿模根除), alpha全量参与颜色混合=毛发/软边淡出保真。
    //     MASK/未声明: 丢线=cutoff(glTF MASK语义)。
    //     真透明素材(glass)整体变单层实写 — 查看器可接受取舍(排序无关化)。
    //   pass3=阴影深度pass(VS专用, FS不到)
    // 不透明批原实现把[cutoff,0.996)丢给pass2但该批永不进pass2 → 放大插值
    // 中间alpha壳面被吃空=镂空穿模(远看mip预平均alpha≈1幸免)。
    float cutoff = max(uPbr2.y, 0.004);
    float dropLine = cutoff;
    if (uMatRp.z > 0.5) dropLine = 0.004;   // BLEND声明: 仅剔全透明底线
    if (alpha < dropLine) discard;
    if (uPass == 1 && alpha < 0.996) {
        discard; // 透明批: 硬texel之外全留给pass2(混合+写深)
    }
    // (pass2 任意 alpha∈(cutoff,0.996) 软texel到此; a>=0.996已在pass1画过 —
    //  pass2再画一遍over(a≈1)结果等价不透明, 无害)

    // ---- 法线/切线基 (世界空间; 双面翻转) ----
    float3 N = normalize(i.vNrm);
    if (dot(N, uCamDir) < 0.0) N = -N;
    float3 T;
    if (abs(N.x) < 0.7) T = normalize(float3(0.0, -N.z, N.y));
    else                T = normalize(float3(-N.z, 0.0, N.x));
    float3 B = cross(N, T);

    // ---- 法线贴图扰动 (解析值噪声梯度 — 仅高光; 与CPU同构) ----
    float3 Nspec = float3(-100.0, -100.0, -100.0);
    float nStr = (uNorm.x > 0.5) ? uNorm.y : 0.0;
    if (nStr > 0.001) {
        float fs = uNorm.z * 0.125;
        float2 nUv = uv * fs;
        float e = 0.06;
        float h0 = vnoise2(nUv, 7.0);
        float dhdx = clamp((vnoise2(nUv + float2(e, 0.0), 7.0) - h0) / e, -2.0, 2.0);
        float dhdy = clamp((vnoise2(nUv + float2(0.0, e), 7.0) - h0) / e, -2.0, 2.0);
        Nspec = N + (T * dhdx + B * dhdy) * (nStr * 0.8);
    }

    // ---- 光源方向重建 (#8865 同构公式见 sceneLightDir) ----
    float3 L = sceneLightDir();

    // ---- 共享PBR核心 (与粒子系统单一事实源) ----
    PbrCoreCtx C;
    C.N = N;
    C.V = uCamDir;
    C.L = L;
    C.lStr = uLight.z;
    C.envAmbient = uEnv;
    C.ambCoef = uLight.w;
    C.aniso = uAniso;
    C.useNormalMap = uNorm.x;
    C.normalStrength = uNorm.y;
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
    // #2566 IBL: 天空cubemap环境镜面+辐照度 (世界空间直采, 无视空间翻转)
    C.iblCtl = float4(uIbl.x > 0.5 ? 1.0 : 0.0, uIbl.y, 0.0, 0.0);
    float3 rgb = pbrShadeCore(baseColor, Nspec, C, uSmp);

    // ---- 预乘输出 (pass0/1 不透明写深; pass2 预乘over混合+写深) ----
    if (uPass == 2) {
        oCol = float4(rgb * alpha, alpha);
    } else {
        oCol = float4(rgb, 1.0);
    }
}
