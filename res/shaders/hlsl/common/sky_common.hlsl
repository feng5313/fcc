
// ============================================================================
// sky_common.hlsl — 天空/海洋共享库: 程序化噪声 + 解析大气散射 + 虚拟相机
//
// 被 hlsl/sky/ps_clouds.hlsl, hlsl/sky/ps_sky.hlsl, hlsl/ocean/ps_ocean.hlsl
// 经 #include 文本展开共用 (shaderMgr 加载期展开)。
// 仅函数/常量, 不声明 cbuffer — 各 PS 自持 cbuffer 并以实参传入。
//
// 坐标系 (世界空间): +Y 上, +Z 视线中心前方, +X 右。
// 图像 UV: (0,0)=左上, +v 向下 (与线框/mask 同空间)。
// 相机模型: 全图高 = fovV, 全图宽 = fovH (由 aspect 派生),
//   地平线 (仰角0) 位于图像 v = horizonV。
// ============================================================================
#ifndef FCC_SKY_COMMON_HLSL
#define FCC_SKY_COMMON_HLSL

static const float SKY_PI = 3.14159265358979;

// ----------------------------------------------------------------------------
// 噪声库 — 全程序化 (无纹理资源)
// ----------------------------------------------------------------------------
float skHash11(float p) {
    p = frac(p * 0.1031);
    p *= p + 33.33;
    p *= p + p;
    return frac(p);
}
float skHash12(float2 p) {
    float3 p3 = frac(float3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}
float skHash13(float3 p3) {
    p3 = frac(p3 * 0.1031);
    p3 += dot(p3, p3.zyx + 31.32);
    return frac((p3.x + p3.y) * p3.z);
}
float3 skHash33(float3 p3) {
    p3 = frac(p3 * float3(0.1031, 0.1030, 0.0973));
    p3 += dot(p3, p3.yxz + 33.33);
    return frac((p3.xxy + p3.yxx) * p3.zyx);
}

// value noise 2D — 平滑插值
float skNoise2(float2 p) {
    float2 i = floor(p), f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = skHash12(i);
    float b = skHash12(i + float2(1, 0));
    float c = skHash12(i + float2(0, 1));
    float d = skHash12(i + float2(1, 1));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}
// gradient noise 3D (Perlin) — #2100 颗粒根治: value noise 的格点值
// 经三线性插值在云面放大后呈"块粒"质感 (风主"颗粒感严重"); 梯度噪声
// 内插的是方向点积 (C² 连续) = 参考项目预烘 Perlin-Worley 的 ALU 等价
float skNoise3(float3 p) {
    float3 i = floor(p), f = frac(p);
    float3 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);   // quintic C²
    float n = 0.0;
    [unroll] for (int c = 0; c < 8; c++) {
        float3 o = float3(c & 1, (c >> 1) & 1, (c >> 2) & 1);
        float3 g = normalize(skHash13(i + o) * 2.0 - 1.0) * 2.0 - 1.0;
        n += dot(g, f - o)
           * ((c & 1) ? u.x : 1.0 - u.x)
           * (((c >> 1) & 1) ? u.y : 1.0 - u.y)
           * (((c >> 2) & 1) ? u.z : 1.0 - u.z);
    }
    return saturate(n * 0.7071 + 0.5);   // 归一化到 0..1 (保持 fbm 幅度域)
}

// FBM 2D — octaves 固定上限, amp 控制实际用量 (编译期展开)
float skFbm2(float2 p, int octaves, float lac, float gain) {
    float v = 0.0, a = 0.5;
    [unroll] for (int i = 0; i < 6; i++) {
        if (i >= octaves) break;
        v += a * skNoise2(p);
        p = p * lac + float2(11.7, 27.3);
        a *= gain;
    }
    return v;
}
// FBM 3D — 体积云主体
float skFbm3(float3 p, int octaves, float lac, float gain) {
    float v = 0.0, a = 0.5;
    [unroll] for (int i = 0; i < 6; i++) {
        if (i >= octaves) break;
        v += a * skNoise3(p);
        p = p * lac + float3(13.1, 7.7, 27.3);
        a *= gain;
    }
    return v;
}
// 真 Perlin 梯度噪声 (#2100 云专用): 旧 skNoise3 的 normalize(标量)=sign()
// 退化为 (1,1,1)/(-3,-3,-3) 对角平面波, fbm 对比度过高 (n std 0.225 vs 真
// Perlin 0.09) = 云面海绵状微斑驳源。ps_ocean/ps_sky 已认可观感不动, 仅
// ps_clouds 换用本版 (C² 连续单位梯度, 值域 saturate(n·0.7071+0.5) 同族)
float skNoise3P(float3 p) {
    float3 i = floor(p), f = frac(p);
    float3 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    float n = 0.0;
    [unroll] for (int c = 0; c < 8; c++) {
        float3 o = float3(c & 1, (c >> 1) & 1, (c >> 2) & 1);
        float3 g = normalize(skHash33(i + o) * 2.0 - 1.0);
        n += dot(g, f - o)
           * ((c & 1) ? u.x : 1.0 - u.x)
           * (((c >> 1) & 1) ? u.y : 1.0 - u.y)
           * (((c >> 2) & 1) ? u.z : 1.0 - u.z);
    }
    return saturate(n * 0.7071 + 0.5);
}
float skFbm3P(float3 p, int octaves, float lac, float gain) {
    float v = 0.0, a = 0.5;
    [unroll] for (int i = 0; i < 6; i++) {
        if (i >= octaves) break;
        v += a * skNoise3P(p);
        p = p * lac + float3(13.1, 7.7, 27.3);
        a *= gain;
    }
    return v;
}
// remap — 云覆盖率塑形核心 (Guerrilla 风格)
float skRemap(float v, float lo, float hi, float nlo, float nhi) {
    return nlo + (nhi - nlo) * saturate((v - lo) / max(hi - lo, 1e-5));
}

// ----------------------------------------------------------------------------
// 大气 — 解析单散射近似 (艺术导向曲线; 参考 Preetham 色彩走向 + 实时近似)
// 线性空间; 输入输出均为线性 RGB
// ----------------------------------------------------------------------------

// 相对气团 (Kasten-Young): 天顶=1, 地平线≈38
// 正确形式基于太阳天顶角度数: am = 1/(cos z + 0.50572(96.07995-z°)^-1.6364)
// (旧实现用 (1-c²)^-1.253 — 天顶算出 0.04, 地平线比值膨胀至 ~200, 日落透射
//  过早归零 → 晨昏云光/太阳盘骤灭 → 天空颜色跳变 #9625)
float skAirMass(float cosZenith) {
    float zDeg = degrees(acos(clamp(cosZenith, -1.0, 1.0)));
    float denom = cosZenith + 0.50572 * pow(max(96.07995 - zDeg, 1.5), -1.6364);
    return 1.0 / max(denom, 0.02);
}

// 阳光穿透色 (低仰角→暖橙红, 浑浊度→整体衰减偏黄)
// 瑞利散射 β∝λ⁻⁴: 蓝衰减最快 (B≈4.4×R, 650/450nm) — 系数通道必须
// R<G<B, 否则正午直射光偏蓝、云/雾全染紫 (R>G>B 是反向错误)
// 标定 (AM1.5 实测): 天顶太阳≈(0.91,0.84,0.72) 微暖白, 地平线≈(0.49,0.29,0.10) 橙红
// #2524 晨昏橙红饱和增强 (风主: 金边/落日橙红饱和度不够): 低仰角做亮度
// 保持的饱和度外推 (色差绕亮度轴放大 1+0.7·duskAmt 倍, 地平线 ~1.7×) —
// 太阳盘辉光/云直射/天空米氏/海面耀斑全链同源变橙红; ramp (0.06,0.5)
// 29°→3° 宽域缓变 (风主: 白亮→橙红过渡要平缓), 高仰角零变化
float3 skSunTransmit(float sunDirY, float turbidity) {
    float am = skAirMass(sunDirY) / skAirMass(1.0);   // 相对天顶气团
    float k = am * (0.35 + 0.22 * (turbidity - 1.0));
    float3 extinct = exp(-float3(0.085, 0.15, 0.28) * k * 1.4);
    float duskAmt = 1.0 - smoothstep(0.06, 0.50, sunDirY);
    float lum = dot(extinct, float3(0.299, 0.587, 0.114));
    extinct = max(lum + (extinct - lum) * (1.0 + 0.7 * duskAmt), 0.0);
    // 地平线下快速衰减 (太阳落下)
    extinct *= smoothstep(-0.12, 0.02, sunDirY);
    return extinct;
}

// 天空基底辐射 (单次散射近似):
//   rd 视线 / sunDir 太阳方向 / turbidity 浑浊度 / moonGlowMoon 夜间月光晕强度
float3 skSkyRadiance(float3 rd, float3 sunDir, float turbidity,
                     float moonLightI, float3 moonCol) {
    float up = rd.y;
    float sunElev = sunDir.y;
    float dayF = smoothstep(-0.10, 0.14, sunElev);         // 昼夜过渡
    float duskF = exp(-abs(sunElev) * 5.5);                 // 晨昏 (太阳近地平线) 峰值
    float twiF = smoothstep(-0.28, -0.02, sunElev) * (1.0 - dayF); // 民用暮光余晖

    // ── 瑞利梯度: 天顶色 / 地平线色 随太阳高度与晨昏混合 ──
    // #9677: 天顶加深加饱和 (纯瑞利湛蓝), 低浊区 (<0.8) 完全无灰化 —
    // 浑浊度0+雾0 → 高饱和深蓝天空
    float3 zenDay = float3(0.036, 0.105, 0.42);
    float3 horDay = float3(0.36, 0.52, 0.88);
    float3 zenNight = float3(0.0022, 0.0045, 0.011);
    float3 horNight = float3(0.010, 0.017, 0.036);
    float3 horDusk = float3(1.00, 0.32, 0.07);   // #2524 晨昏地平线橙红加饱和
    float3 zenDusk = float3(0.10, 0.10, 0.26);

    float3 zen = lerp(zenNight, zenDay, dayF);
    float3 hor = lerp(horNight, horDay, dayF);
    zen = lerp(zen, zenDusk, duskF * 0.75);
    hor = lerp(hor, horDusk, duskF * 0.9);
    hor = lerp(hor, hor * 0.55 + float3(0.10, 0.07, 0.12), twiF * 0.6);

    // 浑浊度: 地平线雾霭增白, 天顶变灰 — 低浊纯净区后移 (#9677:
    // t<0.8 零灰化=纯瑞利; hz 曲线 (t-0.8)/9.2)
    float hz = saturate((turbidity - 0.8) / 9.2);
    hor = lerp(hor, float3(0.72, 0.74, 0.75) * lerp(1.0, 0.45, dayF * 0.0 + 1.0) * (0.25 + 0.75 * dayF), hz * 0.55);
    zen = lerp(zen, zen * 0.6 + float3(0.10, 0.11, 0.13) * dayF, hz * 0.45);

    // 垂直梯度: 地平线带宽随浑浊度/晨昏展宽
    float kGrad = lerp(5.0, 2.6, hz) * lerp(1.0, 0.55, duskF);
    float g = exp(-max(up, 0.0) * kGrad);
    float3 col = lerp(zen, hor, g);

    // ── 米氏前向散射: 太阳盘 + 平滑辉光 ──
    // #9848 太阳重做 (风主: 太阳太大+辉光薄膜环): 旧 pow(cosSun,24/6)
    // 双中频带边界=环感; 参考式平滑晕 — 紧贴高斯+远场反比 (无环带),
    // 盘指数 1280→5120 (角直径 3.75°→1.875° 再减半)
    float cosSun = dot(rd, sunDir);
    float mieAmt = lerp(0.25, 1.0, duskF) * lerp(1.0, 2.2, hz);
    float3 sunTint = skSunTransmit(sunElev, turbidity);
    float ang = acos(clamp(cosSun, -1.0, 1.0));
    float sunDisk = pow(saturate(cosSun), 5120.0) * 1.6;
    float glow = exp(-ang * 60.0) * 0.10
               + 1.0 / (0.02 + ang * 55.0) * 0.0006;
    col += sunTint * (sunDisk + glow) * mieAmt * dayF * (0.35 + 0.65 * g);

    // ── 夜间: 月光晕 + 月色天空抬升 ──
    col += moonCol * moonLightI * pow(saturate(cosSun * 0.5 + 0.5), 5.0) * 0.06 * (1.0 - dayF);

    // 地平线下 (海面/地面方向的暗色收敛, 供反射回退用)
    float below = smoothstep(0.0, -0.18, up);
    col = lerp(col, hor * lerp(0.65, 0.30, hz), below * 0.85);
    return col;
}

// 双叶 HG 相位 (体积云): 前向 g1 + 后向 g2
float skPhaseHG(float cosT, float g1, float g2, float mixF) {
    float p1 = (1.0 - g1 * g1) / (4.0 * SKY_PI * pow(1.0 + g1 * g1 - 2.0 * g1 * cosT, 1.5));
    float p2 = (1.0 - g2 * g2) / (4.0 * SKY_PI * pow(1.0 + g2 * g2 - 2.0 * g2 * cosT, 1.5));
    return lerp(p1, p2, mixF) * 4.0 * SKY_PI;   // 归一到 O(1)
}

// ----------------------------------------------------------------------------
// 虚拟相机: 图像 UV → 世界射线
// ----------------------------------------------------------------------------
float3 skImageUVToRay(float2 iuv, float horizonV, float fovV, float aspect) {
    float fovH = 2.0 * atan(tan(fovV * 0.5) * max(aspect, 1e-4));
    float yaw = (iuv.x - 0.5) * fovH;
    float pitch = (horizonV - iuv.y) * fovV;
    float cp = cos(pitch);
    return float3(sin(yaw) * cp, sin(pitch), cos(yaw) * cp);
}

// 天空地平线颜色快捷取用 (海面环境光/雾色/泡沫光照)
float3 skHorizonColor(float3 sunDir, float turbidity, float moonLightI, float3 moonCol) {
    return skSkyRadiance(float3(0.0, 0.02, 1.0), sunDir, turbidity, moonLightI, moonCol);
}

// 八面体半球映射 (参考 clayjohn v2 clouds.glsl oct_to_vec3 同源)
// 上半球 (y>0) 无 wrap 情形 — encode/decode 互逆
// #2100 45°Y预旋: wrap 角点 (水平圈穿过方形四角=uv wrap不连续点) 从
// yaw 0/90/180/270 移至 yaw±45/±135 — 相机视野±41.5°外 (旧映射正前方
// 水平圈穿 wrap 点 = bicubic 跨边采样污染 = 屏幕中心竖缝根因)
static const float skOctK = 0.70710678;
float3 skOctDecode(float2 e) {          // uv[0,1]² → 单位方向 (y>0)
    float X = e.x - e.y;
    float Z = e.x + e.y - 1.0;
    float Y = 1.0 - abs(X) - abs(Z);
    float3 r = normalize(float3(X, Y, Z));
    return float3(r.x * skOctK + r.z * skOctK, r.y,
                 -r.x * skOctK + r.z * skOctK);   // 逆旋 -45°
}
float2 skOctEncode(float3 d) {          // 方向 (y>0) → uv[0,1]²
    float3 r = float3(d.x * skOctK - d.z * skOctK, d.y,
                      d.x * skOctK + d.z * skOctK);  // 预旋 +45°
    float s = abs(r.x) + abs(r.y) + abs(r.z);
    float X = r.x / s, Z = r.z / s;
    return float2((X + Z + 1.0) * 0.5, (Z + 1.0 - X) * 0.5);
}

// ACES 近似 (Krzysztof Narkowicz) — #2564 提炼为共享单一事实源:
// sky/ocean pass 内 tonemap 与统一出口合成 (composite_exit_ps) 同常数
float3 skAces(float3 c) {
    return (c * (2.51 * c + 0.03)) / (c * (2.43 * c + 0.59) + 0.14);
}

// 简易色调映射 (线性→显示): 电影感 + 可控曝光
float3 skTonemap(float3 c, float exposure) {
    c *= exposure;
    return pow(saturate(skAces(c)), 1.0 / 2.2);
}

// ── #2564 HDR 出口编码 (供 composite_exit_ps 共享) ──
// 线性(0-1, 10000nit 满量程基准) → SMPTE ST 2084 (PQ)
float skPq(float v) {
    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 4096.0 * 128.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = 2413.0 / 4096.0 * 32.0;
    const float c3 = 2392.0 / 4096.0 * 32.0;
    v = pow(saturate(v), m1);
    return pow((c1 + c2 * v) / (1.0 + c3 * v), m2);
}
// 线性 Rec.709 → Rec.2020 (ITU-R BT.2087 官方709→2020矩阵, 全正系数=709
// 色域⊂2020; 由 XYZ→RGB(2020)·RGB(709)→XYZ 相乘派生)。#2564修正: 原1.6605
// 矩阵实为2020→709反向表(编码端直接矩阵致饱和色负值被PQ钳零=偏紫),
// 与下行 sk2020to709 真互逆配对
float3 sk709to2020(float3 c) {
    return float3(
        0.6274 * c.r + 0.3293 * c.g + 0.0433 * c.b,
        0.0691 * c.r + 0.9195 * c.g + 0.0113 * c.b,
        0.0164 * c.r + 0.0880 * c.g + 0.8956 * c.b);
}
// 线性 Rec.2020 → Rec.709 (BT.2087 官方逆表; #2564 CPU 回读端
// dx11MapStagingToBgra R10G10B10A2 分支与此处常数严格一致 — 单一事实源)
float3 sk2020to709(float3 c) {
    return float3(
        1.6605 * c.r - 0.5876 * c.g - 0.0728 * c.b,
       -0.1246 * c.r + 1.1329 * c.g - 0.0083 * c.b,
       -0.0182 * c.r - 0.1006 * c.g + 1.1187 * c.b);
}

// ----------------------------------------------------------------------------
// 线框 mask 宽羽化 (#9750 十五轮D → #10112 mip 版)
// mask 纹理带全 mip 链 (fx_curve_mask GenerateMips): blur 半径按 UV 换算
// texel 数 → mip 级 (log2), SampleLevel 三线 = 硬件连续 box 滤波, 任意
// 半径平滑无锯齿。旧 9-tap 在宽半径 (edgeFade=1 → 0.08 UV ≈ 82 texel)
// 下采样点间隔 ~40px, 斜边/弯边形状丢失 = 融合档锯齿根因。
// 分辨率运行时自取 (交互期 256 / 最终 1024, 硬编码 1024 会使交互期
// blur 带宽 ×4 误差)。
float skMaskBlur(Texture2D tex, SamplerState smp, float2 uv, float radiusUV) {
    uint w, h, lv;
    tex.GetDimensions(0, w, h, lv);
    float mip = log2(max(radiusUV * (float)w, 1.0));
    return tex.SampleLevel(smp, uv, mip).r;
}

// 有序抖动去色带
float skDither(float2 px) {
    return skHash12(px + 0.7) - 0.5;
}

#endif // FCC_SKY_COMMON_HLSL
