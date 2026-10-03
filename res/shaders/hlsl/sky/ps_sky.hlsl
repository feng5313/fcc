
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
    float4 r8;  // xy=screenSize, z=cloudCoverage, w=保留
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

Texture2D sceneTex : register(t0);    // 已渲染画面 (image+softbody)
Texture2D cloudTex : register(t1);    // 体积云 RT (线性 L + alpha)
Texture2D maskTex  : register(t2);    // 天空线框 mask (R8, 图片UV)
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
// 程序化星空 — 天球网格单元 hash (两层) + 闪烁 + 色温 + 银河
// ----------------------------------------------------------------------------
float3 starField(float3 rd, float intensity) {
    float night = (1.0 - dayF);
    if (rd.y < 0.01 || night < 0.03 || intensity <= 0.001) return 0.0;
    float az = atan2(rd.x, rd.z);              // -π..π
    float el = asin(clamp(rd.y, -1.0, 1.0));   // -π/2..π/2
    float horizExt = exp(-max(el, 0.0) * 6.0) * 0.75 + 0.25; // 低空减光(消光)

    float3 col = 0.0;
    // 两层: 细密暗星 / 稀疏亮星
    [unroll] for (int layer = 0; layer < 2; layer++) {
        float cellScale = (layer == 0) ? 96.0 : 34.0;
        float2 sc = float2(az * cellScale / SKY_PI, el * cellScale * 2.0 / SKY_PI);
        float2 cell = floor(sc);
        float2 f = frac(sc);
        float h = skHash12(cell + layer * 61.7);
        // 星在单元内位置 (居中偏移)
        float2 sp = 0.5 + (float2(skHash12(cell + 3.1), skHash12(cell + 9.7)) - 0.5) * 0.72;
        float d = length(f - sp);
        float bright = pow(h, 14.0) * (layer == 0 ? 0.35 : 1.0);
        if (bright > 0.002) {
            // 高斯点 + 闪烁
            float core = exp(-d * d * (layer == 0 ? 320.0 : 180.0));
            float tw = 0.72 + 0.28 * sin(time * (2.0 + 5.0 * h) + h * 43.0);
            // 色温: 暖-冷
            float3 tint = lerp(float3(1.0, 0.82, 0.62), float3(0.68, 0.78, 1.0),
                               skHash12(cell + 17.3));
            col += tint * core * bright * tw * intensity;
        }
    }
    // 银河: 沿大圆带的暗淡云絮
    float3 mwN = normalize(float3(0.42, 0.55, 0.72));
    float band = exp(-pow(dot(rd, mwN), 2.0) * 22.0);
    if (band > 0.02) {
        float neb = skFbm3(rd * 7.0, 4, 2.5, 0.55) * band;
        col += float3(0.55, 0.62, 0.85) * neb * 0.05 * intensity;
        col += float3(0.7, 0.65, 0.6) * neb * neb * 0.04 * intensity;
    }
    return col * night * night * horizExt;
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
    float radius = 0.62;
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

float4 main(PS_IN i) : SV_Target {
    float4 scene = sceneTex.Sample(samp, i.uv);
    float2 iuv = pixelToImageUV(i.pos.xy);
    if (any(iuv < 0.0) || any(iuv > 1.0)) return scene;

    float m = maskTex.Sample(sampMask, iuv).r;
    if (m < 0.015) return scene;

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
    //    至 0.42 — 物理阴天灰幕其实比晴空亮, 游戏惯例反向压出风暴层次
    //    (ACES 压缩: 0.42 线性≈显示 0.62, 全覆盖 lum≈158 < 白天165) ──
    lin *= lerp(1.0, 0.42, smoothstep(0.55, 1.0, cloudCov));

    // ── 色调映射 → 显示空间 (scene 已在显示空间, 分路保原样) ──
    float3 skyDisp = skTonemap(max(lin, 0.0), exposure);
    skyDisp += skDither(i.pos.xy) / 255.0;   // 去色带

    // mask 边缘柔性融合: edgeFade 控制融合带宽度 (mask 自带模糊柔边,
    // 带宽窄→锐利过渡; 宽→渐进过渡)
    float bandW = lerp(0.10, 0.55, saturate(edgeFade));
    float blend = smoothstep(0.5 - bandW * 0.5, 0.5 + bandW * 0.5, m);
    return float4(lerp(scene.rgb, skyDisp, blend), scene.a);
}
