
// ============================================================================
// ps_sky.hlsl — 动态天空合成 (全分辨率通道)
//
// 天空线框 mask 内用全程序化动态天空替代原像素:
//   解析大气 (瑞利/米氏) + 太阳盘 (临边昏暗) + 月亮 (月相/陨石坑/地照)
//   + 程序化星空 (多层/闪烁/色温/银河) + 体积云合成 (ps_clouds 半分辨率RT)
//   + 地平线雾 + mask 边缘柔性融合 (保持原图无缝)
// ============================================================================
#include "hlsl/common/sky_common.hlsl"

cbuffer CB : register(b0) {
    float4 r0;   // xy=imageCenter(DX像素), zw=imageDisp(DX像素)
    float4 r1;   // xy=cosSin, z=horizonV, w=fovV(弧度)
    float4 r2;   // x=aspect, y=time(秒), z=exposure, w=edgeFade
    float4 r3;   // xyz=sunDir, w=sunDiskSize(度)
    float4 r4;   // xyz=moonDir, w=moonIntensity
    float4 r5;   // xyz=sunColor, w=turbidity
    float4 r6;   // xyz=moonColor, w=moonPhase(0新月..0.5满月..1)
    float4 r7;   // x=starIntensity, y=fogDensity, z=dayFactor, w=cloudOn
    float4 r8;  // xy=screenSize, z=cloudCoverage, w=遮挡层位掩码 bit0障碍|bit1树林|bit2草地
    float4 r9;  // x=图片平均亮度(CPU读回), y=光照影响强度, z=闪电亮度, w=保留
};
#define imageCenter  r0.xy
#define imageDisp    r0.zw
#define cosSin       r1.xy
#define horizonV     r1.z
#define fovV         r1.w
#define aspect       r2.x
#define time         r2.y
#define exposure     r2.z
#define edgeFade     r2.w
#define sunDir       r3.xyz
#define sunDiskSize  r3.w
#define moonDir      r4.xyz
#define moonI        r4.w
#define sunColor     r5.xyz
#define turbidity    r5.w
#define moonColor    r6.xyz
#define moonPhase    r6.w
#define starInt      r7.x
#define fogDensity   r7.y
#define dayF         r7.z
#define cloudOn      r7.w
#define screenSize   r8.xy
#define cloudCov     r8.z
#define occlBits     r8.w
#define imgMeanLum   r9.x
#define lightInfl    r9.y
#define flashI       r9.z

Texture2D sceneTex : register(t0);    // 已渲染画面 (image+softbody)
Texture2D cloudTex : register(t1);    // 体积云 RT (线性 L + alpha)
Texture2D maskTex  : register(t2);    // 天空线框 mask (R8, 图片UV)
Texture2D obstTex  : register(t3);    // 遮挡层1: 障碍线框 (Prop/Face/Cloth)
Texture2D forestTex : register(t4);   // 遮挡层2: 树林线框 (#9641 树冠遮挡天空)
Texture2D grassTex : register(t5);    // 遮挡层3: 草地线框 (#9641 草丛遮挡天空)
SamplerState samp : register(s0);
SamplerState sampMask : register(s1);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float2 pixelToImageUV(float2 px) {
    float2 d = px - imageCenter;
    float2 l = float2(cosSin.x * d.x + cosSin.y * d.y,
                      -cosSin.y * d.x + cosSin.x * d.y);
    return float2(l.x / max(imageDisp.x, 1e-3) + 0.5,
                  l.y / max(imageDisp.y, 1e-3) + 0.5);
}

// ----------------------------------------------------------------------------
// 程序化星空 — 三层网格 hash + 真实天球角距离渲染 (chord²=2-2·dot)
// 星星尺寸以 像素/弧度 标定: 背景星~1px / 主星~1.5px / 亮星≤3px (#9633);
// 角距离各向同性 → 屏幕圆斑无椭圆。 4颗行星: hash选中, ~6px圆斑不闪烁。
// ----------------------------------------------------------------------------
float3 starField(float3 rd, float intensity) {
    float night = (1.0 - dayF);
    if (rd.y < 0.01 || night < 0.03 || intensity <= 0.001) return 0.0;
    float az = atan2(rd.x, rd.z);              // -π..π
    float el = asin(clamp(rd.y, -1.0, 1.0));   // -π/2..π/2
    float horizExt = exp(-max(el, 0.0) * 5.0) * 0.8 + 0.2; // 低空大气消光
    float pxPerRad = max(screenSize.y / max(fovV, 1e-3), 40.0); // 屏幕像素/弧度

    float3 col = 0.0;
    // 强度→密度 (#9624-11): 高强度时星等幂律放松 (更多暗星可见) —
    // 满档时星空浓密 + 银河醒目
    float dens = saturate(intensity * 0.5 - 0.15);
    [unroll] for (int layer = 0; layer < 3; layer++) {
        float cellScale = (layer == 0) ? 210.0 : (layer == 1) ? 72.0 : 28.0;
        float magPow = (layer == 0) ? 4.5f : (layer == 1) ? 12.0 : 24.0;
        magPow *= 1.0 - 0.38 * dens;              // 放松星等阈值 → 增密
        float amp    = (layer == 0) ? 0.30f : (layer == 1) ? 1.2f  : 3.2f;
        amp *= 1.0 + 0.5 * dens;
        float pxSize = (layer == 0) ? 0.5f  : (layer == 1) ? 0.8f  : 1.35f;
        float2 sc = float2(az * cellScale / SKY_PI, el * cellScale * 2.0 / SKY_PI);
        float2 cell = floor(sc);
        float h = skHash12(cell + layer * 61.7);
        float2 sp = 0.5 + (float2(skHash12(cell + 3.1), skHash12(cell + 9.7)) - 0.5) * 0.8;
        float bright = pow(h, magPow) * amp;
        if (bright < 0.0025) continue;
        // cell+偏移 → 天球方向 (与 rd 同参数化: az=π/cellScale×cell, el=π/2cS×cell)
        float azC = (cell.x + sp.x) * SKY_PI / cellScale;
        float elC = (cell.y + sp.y) * SKY_PI / (cellScale * 2.0);
        float ce = cos(elC);
        float3 dir = float3(sin(azC) * ce, sin(elC), cos(azC) * ce);
        // 角距离 → 弦长平方 (小角近似, 各向同性圆)
        float chord2 = max(2.0 - 2.0 * dot(rd, dir), 0.0);
        float planet = (layer == 2 && h > 0.9965) ? 1.0 : 0.0;
        float sigRad = (planet > 0.5 ? 2.3f : pxSize) / pxPerRad;   // σ(弧度)
        float g = chord2 / (2.0 * sigRad * sigRad);
        float core = exp(-g);
        if (planet > 0.5) core = saturate(1.0 - g * 0.55);          // 圆斑 plateau
        // 大气闪烁: 双频拍频 (湍流包络×快速抖动), 低空湍流强;
        // 行星不闪 (角直径大, 湍流平均)
        float twf = sin(time * (1.6 + 5.5 * h) + h * 47.0)
                  * sin(time * (7.0 + 11.0 * h) + h * 13.0);
        float tw = lerp(1.0, 0.70 + 0.30 * twf,
                        (layer == 2 ? 0.95 : 0.5) * horizExt * (1.0 - planet));
        // B-V 色温
        float bv = skHash12(cell + 17.3);
        float3 tint = lerp(float3(1.0, 0.78, 0.55), float3(0.62, 0.74, 1.0), bv);
        float starAmp = bright * (planet > 0.5 ? 2.2 : 1.0);
        col += tint * core * starAmp * tw;
    }
    // 银河: 大圆带云絮 + 暗尘埃带 (吸收裂隙); 高强度时云絮/核心增亮
    float3 mwN = normalize(float3(0.42, 0.55, 0.72));
    float band = exp(-pow(dot(rd, mwN), 2.0) * 22.0);
    if (band > 0.02) {
        float neb = skFbm3(rd * 7.0, 4, 2.5, 0.55);
        float dust = skFbm3(rd * 11.0 + 5.7, 3, 2.7, 0.6);   // 尘埃带
        float mw = neb * saturate(1.15 - dust * 1.25) * band;
        col += float3(0.55, 0.62, 0.85) * mw * (0.05 + 0.06 * dens) * intensity;
        col += float3(0.7, 0.65, 0.6) * mw * mw * (0.04 + 0.05 * dens) * intensity;
    }
    return col * intensity * night * night * horizExt;
}

// ----------------------------------------------------------------------------
// 太阳盘 — 临边昏暗 + 过渡边
// ----------------------------------------------------------------------------
float3 sunDisk(float3 rd, float3 sd) {
    float cosA = dot(rd, sd);
    float angDeg = degrees(acos(clamp(cosA, -1.0, 1.0)));
    float radius = max(sunDiskSize, 0.05);
    if (angDeg > radius * 3.0) return 0.0;
    float3 trans = skSunTransmit(sd.y, turbidity);
    float edge = smoothstep(radius * 1.9, radius * 0.85, angDeg);
    float limb = pow(saturate(cosA), 0.42);          // 临边昏暗
    float glow = exp(-angDeg / (radius * 0.9)) * 0.5;
    return sunColor * trans * (edge * limb * 90.0 + glow * 2.2);
}

// ----------------------------------------------------------------------------
// 月亮盘 — 球面明暗 + 月相 + 程序化月海/环形山 + 地照
// ----------------------------------------------------------------------------
float3 moonDisk(float3 rd, float3 md) {
    float cosA = dot(rd, md);
    float angDeg = degrees(acos(clamp(cosA, -1.0, 1.0)));
    float radius = 1.24;   // 视觉尺度加倍 (#8): 与太阳盘(1.35)平衡
    if (angDeg > radius * 2.6) return 0.0;
    // 磁盘局部坐标 (bx,by ⊥ md)
    float3 up = abs(md.y) < 0.98 ? float3(0, 1, 0) : float3(0, 0, 1);
    float3 bx = normalize(cross(up, md));
    float3 by = cross(md, bx);
    float2 duv = float2(dot(rd, bx), dot(rd, by)) / sin(radians(radius));
    float r2 = dot(duv, duv);
    if (r2 > 1.0) return 0.0;
    float3 N = float3(duv, sqrt(1.0 - r2));            // 球面法线 (朝向观察者)
    // 月面纹理: 月海低频 + 环形山高频
    float mare = skFbm2(duv * 3.2 + 4.7, 4, 2.6, 0.55);
    float crater = skFbm2(duv * 14.0, 3, 2.3, 0.55);
    float albedo = 0.36 + 0.30 * smoothstep(0.35, 0.65, mare)
                 + 0.14 * crater - 0.05;
    // 月相: 相位角绕月轴旋转的太阳方向
    float ang = 2.0 * SKY_PI * moonPhase - SKY_PI;
    float3 Lm = normalize(float3(sin(ang), 0.18, cos(ang)));
    float lam = saturate(dot(N, Lm));
    lam = pow(lam, 0.8) * smoothstep(-0.02, 0.12, lam); // 明暗界线柔化
    float edgeSoft = smoothstep(1.0, 0.92, r2);          // 临边
    // 地照: 暗面微弱蓝光 (地球反照)
    float earthshine = 0.012 * (1.0 - lam) * smoothstep(0.0, 0.35, moonPhase)
                     * smoothstep(1.0, 0.3, abs(moonPhase - 0.5) * 2.0 + 0.3);
    float3 col = moonColor * albedo * (lam + earthshine) * edgeSoft * moonI * 2.4;
    // 月晕 (薄)
    col += moonColor * moonI * exp(-angDeg / (radius * 1.6)) * 0.10;
    return col;
}

// ----------------------------------------------------------------------------
// 场景光照评分 (#9631): 时间/天气导致的明暗/颜色影响全图(含非天空/水面
// 区域)。 图片编辑式调光调色: HDR强度 + 亮度自适应(评估整图均值) +
// 色相(暮暖/夜蓝) + 饱和度 + 对比度, 昼=恒等(照片原样, 零回归)。
// gamma 往返保持照片反差特性, 不走 ACES。
// ----------------------------------------------------------------------------
float3 sceneLight(float3 disp) {
    if (lightInfl <= 0.001) return disp;
    float nightF = 1.0 - dayF;
    float duskF = exp(-abs(sunDir.y) * 5.5);
    float stormF = smoothstep(0.55, 1.0, cloudCov);

    // ── HDR 强度: 昼 1.0 → 夜 0.14 (月光抬升) ──
    float inten = lerp(1.0, 0.14 + 0.06 * moonI, nightF);

    // ── 亮度自适应: 以 0.45 为基准线性亮度, 亮图多压暗图少压
    //    (CPU 16×16 读回 imgMeanLum, 4s 懒刷新自动适配换图) ──
    float adapt = clamp(0.45 / max(imgMeanLum, 0.06), 0.55, 2.2);
    inten *= lerp(1.0, adapt, nightF * 0.85);

    // ── 风暴压暗 (与天空同族, 略浅保持画面可读) ──
    float storm = lerp(1.0, 0.52, stormF);

    // ── 闪电瞬时打光 (#9632): 夜间效果最显著 ──
    float flashTint = 0.0;
    if (flashI > 0.001) {
        inten += flashI * (2.6 + 1.6 * nightF);
        flashTint = flashI * 0.35;
    }

    // ── 色相: 晨昏暖橙 / 夜间月光蓝 / 闪光冷白 ──
    float3 warmTint  = lerp(float3(1, 1, 1), float3(1.08, 0.78, 0.55), duskF * 0.6);
    float3 nightTint = lerp(float3(1, 1, 1), float3(0.62, 0.74, 1.12), nightF * 0.85);
    float3 tint = warmTint * nightTint;
    tint = lerp(tint, float3(0.85, 0.92, 1.12), flashTint);

    // ── HDR 曝光 (线性域) ──
    float3 lin = pow(saturate(disp), 2.2);
    lin *= lerp(1.0, inten * tint * storm, lightInfl);
    float3 g = pow(saturate(lin), 1.0 / 2.2);

    // ── 调色 (gamma 域, 图片编辑式): 饱和度 + 对比度 ──
    // 夜: 去饱和 0.74/柔对比 0.94 (月光下色彩衰减); 晨昏: 饱和 1.12/
    // 对比 1.06 (金辉浓郁); 风暴: 去饱和 0.88 (灰调)
    float sat = lerp(1.0, 0.74, nightF * 0.8)
              * lerp(1.0, 1.12, duskF * 0.5)
              * lerp(1.0, 0.88, stormF * 0.7);
    float con = lerp(1.0, 0.94, nightF * 0.7)
              * lerp(1.0, 1.06, duskF * 0.4);
    if (abs(sat - 1.0) > 0.003) {
        float lum = dot(g, float3(0.299, 0.587, 0.114));
        g = lerp(float3(lum, lum, lum), g, sat);
    }
    if (abs(con - 1.0) > 0.003)
        g = lerp(float3(0.5, 0.5, 0.5), g, con);

    return lerp(disp, saturate(g), saturate(lightInfl));
}

float4 main(PS_IN i) : SV_Target {
    float4 scene = sceneTex.Sample(samp, i.uv);
    float2 iuv = pixelToImageUV(i.pos.xy);
    if (any(iuv < 0.0) || any(iuv > 1.0)) return scene;

    float m = maskTex.Sample(sampMask, iuv).r;

    // 线框外 (及融合带的原图分量): 施加场景光照评分 (#9631)
    float3 sceneG = sceneLight(scene.rgb);
    if (m < 0.015) return float4(sceneG, scene.a);

    float3 rd = skImageUVToRay(iuv, horizonV, fovV, aspect);

    // ── 天空基底 (线性) ──
    float3 lin = skSkyRadiance(rd, sunDir, turbidity, moonI, moonColor);
    lin *= 1.30;   // 整体系数 (曲线标定于观感, 压地平线过曝)

    // 星空 / 太阳 / 月亮 (全被云遮挡)
    lin += starField(rd, starInt);
    lin += sunDisk(rd, sunDir) * smoothstep(-0.06, 0.02, sunDir.y);
    if (moonI > 0.001) lin += moonDisk(rd, moonDir);

    // ── 体积云合成: C = base*T + L ──
    float cloudA = 0.0;
    if (cloudOn > 0.5) {
        float4 cl = cloudTex.Sample(samp, i.uv);
        cloudA = cl.a;
        lin = lin * (1.0 - cloudA) + max(cl.rgb, 0.0);
    }

    // ── 地平线雾 (海面/低空空气透视) ──
    if (fogDensity > 0.001) {
        float3 hazeCol = skHorizonColor(sunDir, turbidity, moonI, moonColor) * 1.35;
        float f = fogDensity * exp(-max(rd.y, 0.0) * 7.0);
        lin = lerp(lin, hazeCol, saturate(f));
    }

    // ── 风暴压暗 (3A scene grade): 覆盖率>0.55 起整幕 (天空+云+雾) 线性压暗
    //    至 0.14 — 物理阴天云幕本质亮白(散射修复后更亮), 游戏惯例反向深压
    //    出风暴阴沉层次。 标定(实测线性): 0.30→天空188, 0.22→170,
    //    0.14→~145 (明显低于晴天蓝天主导区) ──
    lin *= lerp(1.0, 0.14, smoothstep(0.55, 1.0, cloudCov));

    // ── 色调映射 → 显示空间 (scene 已在显示空间, 分路保原样) ──
    float3 skyDisp = skTonemap(max(lin, 0.0), exposure);
    skyDisp += skDither(i.pos.xy) / 255.0;   // 去色带

    // mask 边缘柔性融合: edgeFade 控制融合带宽度 (mask 自带模糊柔边,
    // 带宽窄→锐利过渡; 宽→渐进过渡); 范围加倍 (#4)
    float bandW = lerp(0.20, 1.10, saturate(edgeFade));
    float blend = smoothstep(0.5 - bandW * 0.5, 0.5 + bandW * 0.5, m);

    // ── 前景遮挡 (#9634/#9641): 障碍(Prop/Face/Cloth)/树林(树冠)/草地(草丛)
    //    线框在天空线框内时, 其轮廓处保留原图 (树/山/塔挡住天空);
    //    位掩码按需采样未激活层, blend *= (1-遮挡度) 边缘柔化一致 ──
    uint bits = (uint)occlBits;
    float occl = 0.0;
    if (bits & 1u)
        occl = max(occl, obstTex.Sample(sampMask, iuv).r);
    if (bits & 2u)
        occl = max(occl, forestTex.Sample(sampMask, iuv).r);
    if (bits & 4u)
        occl = max(occl, grassTex.Sample(sampMask, iuv).r);
    if (occl > 0.001)
        blend *= (1.0 - saturate(occl));
    return float4(lerp(sceneG, skyDisp, blend), scene.a);
}
