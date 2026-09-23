#version 430 core
// ============================================================================
// fs_scene_mesh.glsl — 通用GPU场景渲染 FS (#1876 纯GPU渲染架构)
//
// PBR着色核心 = glsl/common/pbr_core.glsl (与粒子系统鱼群/昆虫 fs_particle_mesh
// 单一事实源共享) — 观感与 #1873 CPU光栅 pbrShadeFbx 逐项同构 (fish.png验收):
//   wrap双面漫反射 + 环境光黑图兜底0.30 + GGX双叶高光(窄roughness+宽0.75)
//   + Schlick/Smith + 各向异性HSV结构色掠射角色相偏移 + 解析值噪声法线贴图
//   (仅高光) + 水下波纹UV扰动开关
// 输出: 预乘alpha (pass0/1=(rgb,1)不透明; pass2=(rgb·a, a)软alpha over)
// pass: 0=不透明 1=透明批不透明texel(cutoff discard, a<1丢弃) 2=透明软alpha
// ============================================================================
#include "glsl/common/pbr_core.glsl"

in vec3 vWorld;
in vec3 vNrm;
in vec2 vUV;

uniform sampler2D uTex;
// 材质 (draw端uniform + SSBO双通道 — SSBO为准, uniform兜底)
uniform vec4 uMatBase;   // baseColor rgba
uniform vec4 uMatRp;     // [roughness, texFlag(1=有贴图texel直出), -, -]
uniform int uSubMatIdx;  // 本子网格材质索引 (VS/FS同声明链接)
// 全局 (与CPU RenderPbrParams同源)
uniform vec3 uCamDir;    // 视线方向(帧常数 = normalize(target-eye), CPU同款)
uniform vec4 uLight;     // [lightRoll°, lightPitch°, lightStr, envAmbientCoef]
uniform vec3 uEnv;       // 全局环境光颜色(图片平均色)
uniform vec4 uAniso;     // [anisoR, anisoG, anisoB, anisoStrength]
uniform vec4 uNorm;      // [useNormalMap, normalStrength, normalFreq, specScale]
uniform vec4 uPbr2;      // [metallic, alphaCutoff, rippleOn, rippleAmp]
uniform vec4 uPbr3;      // [rippleScale, uvWrapU, uvWrapV, pass]
uniform int uPass;       // 0=不透明 1=透明硬texel 2=透明软alpha

layout(std430, binding=4) buffer MatParamBuf { vec4 matParams[]; }; // 2/材质

out vec4 fragColor;

// ============================================================================
// 解析值噪声梯度法线 (与CPU fbxValueNoise 逐项同构 — seed=7)
// ============================================================================
float vnoiseHash(vec2 cell, float s){
    uint xi = uint(int(floor(cell.x)));
    uint yi = uint(int(floor(cell.y)));
    uint su = uint(s);
    uint h = xi * 374761393u + yi * 668265263u + su * 1274126177u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return float((h ^ (h >> 16)) & 0xFFFFFFu) * (1.0 / 16777216.0);
}
float vnoise2(vec2 p, float s){
    vec2 xi = floor(p);
    vec2 xf = p - xi;
    vec2 u = xf * xf * (3.0 - 2.0 * xf);
    vec2 v = xf * xf * (3.0 - 2.0 * xf);
    v = smoothstep(vec2(0.0), vec2(1.0), xf);
    float a = vnoiseHash(xi, s);
    float b = vnoiseHash(xi + vec2(1.0, 0.0), s);
    float c = vnoiseHash(xi + vec2(0.0, 1.0), s);
    float d = vnoiseHash(xi + vec2(1.0, 1.0), s);
    return mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
}

// ---- 光源方向重建 (与粒子fsLightDir同构: #8865 pitch向roll屏幕方位俯仰插值) ----
// (90,90)→(0,1,0)天顶直射; pitch=0→Rz(roll)·L0零回归; (270,90)底光; 180逆光;
// 全域无零向量。独立函数作用域: A/B 局部命名与 main() 切线基 B 隔离
// (#8865内联进main致B同作用域重声明, FS编译失败=FBX查看黑屏根因)
vec3 sceneLightDir(){
    float rr = radians(uLight.x);
    float pr = radians(uLight.y);
    float cr = cos(rr), sr = sin(rr);
    vec3 A = vec3(cr * 0.3 - sr * 0.4, sr * 0.3 + cr * 0.4, 0.8);
    vec3 B = vec3(-cr, sr, 0.0);
    return normalize(cos(pr) * A + sin(pr) * B);
}

void main(){
    // ---- 材质参数 (SSBO直取; 索引越界兜底draw端uniform) ----
    // SSBO布局: matParams[mi*2+0]=baseColor, matParams[mi*2+1]=[roughness,texIdx,-,-]
    int mi = uSubMatIdx;
    vec4 mBase = uMatBase;
    float roughness = uMatRp.x;
    float texFlag = uMatRp.y;                 // 1=有贴图(texel直出覆盖diffuse)
    if (mi >= 0 && mi < matParams.length() / 2) {
        mBase = matParams[mi * 2 + 0];
        vec4 rp = matParams[mi * 2 + 1];
        roughness = rp.x;
        texFlag = step(0.0, rp.y);            // texIdx>=0 → 有贴图
    }
    roughness = clamp(roughness, 0.02, 1.0);

    // ---- 贴图采样 (trilinear; UV寻址由draw端wrap参数控制) ----
    vec2 uv = vUV;
    float rippleOn = uPbr2.z;
    if (rippleOn > 0.5) {
        // #1873 水下波纹UV扰动 (与CPU光栅逐项同构)
        float rs = uPbr3.x;
        float wu = sin((uv.x * rs + uv.y * rs * 0.7) * 6.2831853 + rs);
        float wv = cos((uv.y * rs * 1.3 - uv.x * rs * 0.6) * 6.2831853);
        uv += vec2(wu, wv) * uPbr2.w * 0.02;
    }
    vec4 texel = texture(uTex, uv);
    // CPU pbrShadeFbx 同构: 有贴图 → base=texel.rgb(不乘材质色, 3DMax语义);
    // 无贴图 → base=材质baseColor (顶点色缺省白不参与)
    vec3 baseColor = mix(mBase.rgb, texel.rgb, texFlag);
    float alpha = mBase.a;
    if (texFlag > 0.5) alpha *= texel.a;

    // ---- alpha档 (与CPU光栅一致: cutoff丢弃, 不透明档/软档分流) ----
    float cutoff = max(uPbr2.y, 0.004);
    if (alpha < cutoff) discard;
    if (uPass != 2 && alpha >= 0.996) {
        // 不透明输出
    } else if (uPass != 2) {
        discard; // pass0/1 遇软texel → 留给pass2
    }
    // (pass2 任意 alpha∈(cutoff,0.996) 软texel到此; a>=0.996已在pass1画过 —
    //  pass2再画一遍over(a≈1)结果等价不透明, 无害)

    // ---- 法线/切线基 (世界空间; 双面翻转) ----
    vec3 N = normalize(vNrm);
    if (dot(N, uCamDir) < 0.0) N = -N;
    vec3 T;
    if (abs(N.x) < 0.7) T = normalize(vec3(0.0, -N.z, N.y));
    else                T = normalize(vec3(-N.z, 0.0, N.x));
    vec3 B = cross(N, T);

    // ---- 法线贴图扰动 (解析值噪声梯度 — 仅高光; 与CPU同构) ----
    vec3 Nspec = vec3(-100.0);
    float nStr = (uNorm.x > 0.5) ? uNorm.y : 0.0;
    if (nStr > 0.001) {
        float fs = uNorm.z * 0.125;
        vec2 nUv = uv * fs;
        float e = 0.06;
        float h0 = vnoise2(nUv, 7.0);
        float dhdx = clamp((vnoise2(nUv + vec2(e, 0.0), 7.0) - h0) / e, -2.0, 2.0);
        float dhdy = clamp((vnoise2(nUv + vec2(0.0, e), 7.0) - h0) / e, -2.0, 2.0);
        Nspec = N + (T * dhdx + B * dhdy) * (nStr * 0.8);
    }

    // ---- 光源方向重建 (#8865 同构公式见 sceneLightDir) ----
    vec3 L = sceneLightDir();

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
    vec3 rgb = pbrShadeCore(baseColor, Nspec, C);

    // ---- 预乘输出 (pass0/1 不透明写深; pass2 软alpha over混合) ----
    if (uPass != 2) {
        fragColor = vec4(rgb, 1.0);
    } else {
        fragColor = vec4(rgb * alpha, alpha);
    }
}
