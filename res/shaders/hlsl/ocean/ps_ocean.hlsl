
// ============================================================================
// ps_ocean.hlsl — 3A 海洋/湖泊水体 (全分辨率后处理通道)
//
// 水面线框 mask 内以物理化海洋渲染替代原图水面 (水波特效进阶版):
//   Gerstner 多向倍频波 + 程序化细节法线 + 交互波 (水波高度场: 鼠标/雨/声浪)
//   + 屏幕空间平面反射 (绕地平线镜像采样: 反射动态天空+岸上景物)
//   + 折射 (采原图 + 水深吸收/散射) + Schlick Fresnel
//   + GGX 太阳耀斑/月光 + 浪尖/岸边/雨滴泡沫 + 大气透视
// 几何: 海洋自带地平线 = 本列水面线框mask顶缘 (#10112三轮: 天际线是天空
// 属性, 海洋渲染不理会之 — 天池/人工水面); 相机高 camH, 水面平面 y=0。
// ============================================================================
#include "hlsl/common/sky_common.hlsl"

cbuffer CB : register(b0) {
    float4 r0;   // xy=imageCenter(DX像素), zw=imageDisp(DX像素)
    float4 r1;   // xy=cosSin, z=horizonV, w=fovV(弧度)
    float4 r2;   // x=aspect, y=time(秒), z=camHeight(m), w=exposure
    float4 r3;   // xy=风Worldxz(单位向量), z=waveHeight(m), w=waveLength(m)
    float4 r4;   // x=choppy, y=waveDetail, z=waveSpeed, w=reflStr
    float4 r5;   // x=refrStr, y=clarity, z=foamAmt, w=sunGlitter
    float4 r6;   // xyz=shallowColor, w=deepMixBias
    float4 r7;   // xyz=deepColor, w=shoreFoamWidth(UV)
    float4 r8;   // xyz=sunDir, w=dayFactor
    float4 r9;   // xyz=moonDir, w=moonIntensity
    float4 r10;  // xyz=sunColor, w=turbidity
    float4 r11;  // xyz=moonColor, w=edgeFade
    float4 r12;  // xy=screenSize, z=rippleRes, w=rippleStr
    float4 r13;  // x=rippleOn, y=fogDensity, z=波数(层), w=云覆盖率
    float4 r14;  // x=闪电亮度(#9632), y=障碍mask有效(#9634), z=历史帧有效(#9642-5), w=粒子overlay翻转(#9657)
    float4 r15;  // xy=粒子overlay绘制矩形origin(窗口像素), zw=矩形尺寸 (#9657)
    float4 r16;  // xy=FFT级联0 uvScale(1/tile), z=dispScale, w=normScale (#2100)
    float4 r17;  // FFT级联1 同上
    float4 r18;  // x=fftOn, y=normalStr, z=skyOn(#10112天空mask有效), w=保留 (#2100)
    float4 r19;  // x=云影强度, y=cloudBase, z=cloudThick, w=cloudEvolve (#2100云影)
    float4 r20;  // xy=云风m/s世界xz, z=cloudDensity, w=保留 (#2100云影)
    float4 r21;  // x=oceanHorizon 水面线框bbox顶边=海洋几何地平线 (#10112)
};
#define cloudCover  r13.w
#define flashI      r14.x
#define obstOn      r14.y
#define histOn      r14.z
#define partFlip    r14.w
#define partOrig    r15.xy
#define partSize    r15.zw
#define imageCenter  r0.xy
#define imageDisp    r0.zw
#define cosSin       r1.xy
#define horizonV     r1.z
#define fovV         r1.w
#define aspect       r2.x
#define time         r2.y
#define camH         r2.z
#define exposure     r2.w
#define windXZ       r3.xy
#define waveHeight   r3.z
#define waveLength   r3.w
#define choppy       r4.x
#define waveDetail   r4.y
#define waveSpeed    r4.z
#define reflStr      r4.w
#define refrStr      r5.x
#define clarity      r5.y
#define foamAmt      r5.z
#define sunGlitter   r5.w
#define shallowCol   r6.xyz
#define deepMixBias  r6.w
#define deepCol      r7.xyz
#define shoreFoamW   r7.w
#define sunDir       r8.xyz
#define dayF         r8.w
#define moonDir      r9.xyz
#define moonI        r9.w
#define sunColor     r10.xyz
#define turbidity    r10.w
#define moonColor    r11.xyz
#define edgeFade     r11.w
#define screenSize   r12.xy
#define rippleRes    r12.z
#define rippleStr    r12.w
#define rippleOn     r13.x
#define fogDensity   r13.y
#define waveLayers   r13.z
#define skyOn        r18.z
#define cloudShadow  r19.x
#define cloudBase    r19.y
#define cloudThick   r19.z
#define cloudEvolve  r19.w
#define windVX       r20.x
#define windVZ       r20.y
#define cloudDens    r20.z
#define oceanHorizon r21.x

Texture2D sceneTex  : register(t0);   // 天空pass后的画面 (折射源)
Texture2D maskTex   : register(t1);   // 水面线框 mask (R8)
Texture2D rippleTex : register(t2);   // 交互波高度场 (RG32F: R=height, 图片UV各向异性空间)
Texture2D obstTex   : register(t3);   // 障碍线框 mask (#9634: 船桥/岸景遮挡水面)
Texture2D histTex   : register(t4);   // 历史帧 (#9642-5: 上一帧全特效画面, SSR反射源)
Texture2D partTex   : register(t5);   // 粒子overlay (#9657: 折射底部水下粒子/鱼群)
Texture2D worleyTex : register(t6);   // worley图集 (#9656二轮: 泡沫形态/演化)
Texture2DArray fftDispTex : register(t7);  // FFT 位移图 xyz (#2100: 级联0/1)
Texture2DArray fftNormTex : register(t8);  // FFT 法线图 xy=梯度 z=Jxx w=泡沫场 (#2100)
Texture2D skyMaskTex : register(t9);  // 天空线框 mask (#10112: 重叠带动态全遮盖)
SamplerState samp : register(s0);
SamplerState sampMask : register(s1);
SamplerState sampW : register(s2);   // WRAP (#9656二轮: worley平铺采样)
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

static const float G_ACC = 9.81;

float2 pixelToImageUV(float2 px) {
    float2 d = px - imageCenter;
    float2 l = float2(cosSin.x * d.x + cosSin.y * d.y,
                      -cosSin.y * d.x + cosSin.x * d.y);
    return float2(l.x / max(imageDisp.x, 1e-3) + 0.5,
                  l.y / max(imageDisp.y, 1e-3) + 0.5);
}
float2 imageUVToScreenUV(float2 iuv) {
    float2 local = (iuv - 0.5) * imageDisp;
    float2 sp = imageCenter + float2(
        cosSin.x * local.x - cosSin.y * local.y,
        cosSin.y * local.x + cosSin.x * local.y);
    return sp / max(screenSize, float2(1, 1));
}

// 图片UV → 交互波高度场UV (与 dx11_ripples imageToHf 相同的各向异性映射)
float2 imageToHf(float2 s, float asp) {
    if (asp < 1.0) return float2(s.x * asp, s.y);
    return float2(s.x, s.y / asp);
}

// ----------------------------------------------------------------------------
// Gerstner 波列 — #9743 GodotOceanWaves 移植: TMA/JONSWAP 谱形八度振幅
// (能量峰=waveLength, 能级=waveHeight, UI 语义不变) + Hasselmann 方向权重
// (长波窄/短波宽) + 有限水深色散 ω=√(g·k·tanh(k·D)), D=6m 河/湖尺度
// (与 dx11_ripples 波速对齐公式同值)。返回坡度/波高/位移 Jacobian 分量
// (Jacobian 供白帽泡沫与坡度修正法线)。
// LOD: 远距高频衰减 (亚像素波混叠防护)
// ----------------------------------------------------------------------------
struct WaveSum { float2 grad; float h; float3 jac; };  // jac=(∂Dx/∂x, ∂Dz/∂z, ∂Dx/∂z)

WaveSum gerstnerWaves(float2 xz, float dist) {
    WaveSum ws = { float2(0, 0), 0.0, float3(0, 0, 0) };
    int n = (int)clamp(waveLayers, 2.0, 10.0);
    float windAng = atan2(windXZ.y, windXZ.x);
    float L0 = max(waveLength, 1.0);
    float t = time * waveSpeed;
    const float DEPTH = 6.0;                          // 水深 m (dx11_ripples 同值)
    float kp = 2.0 * SKY_PI / L0;
    float wp = sqrt(G_ACC * kp * tanh(kp * DEPTH));   // 峰频率 (谱峰固定在 L0)

    // 第一遍: 谱形八度振幅 (JONSWAP γ=3.3; a∝√(S·Δω), 方向权重并入后归一)
    // 性能(#9745): 谱形只依赖uniform但PS无法跨像素共享 — 每像素计算已极简:
    // γ^r 并入exp指数 + w⁻⁵ 乘法化, 每八度仅 2×exp + 1×pow + 1×sqrt
    float ampRaw[10];
    float ampSum = 0.0;
    [loop] for (int i = 0; i < 10; i++) {
        ampRaw[i] = 0.0;
        if (i >= n) break;
        float L = L0 * pow(0.58, (float)i);
        float k = 2.0 * SKY_PI / L;
        float w = sqrt(G_ACC * k * tanh(min(k * DEPTH, 20.0)));
        float sig = (w <= wp) ? 0.07 : 0.09;
        float dw_n = (w - wp) / (sig * wp);           // (ω-ωp)/(σ·ωp)
        // S·dw ∝ exp(-1.25·q⁴ - 1.1939·exp项)·ω⁻⁴ — q=ωp/ω, ln(3.3)=1.1939
        float q = wp / w;
        float q2 = q * q;
        float Sx = exp(-1.25 * q2 * q2 - 1.1939 * exp(-0.5 * dw_n * dw_n))
                 / (w * w * w * w);
        float dw = w * 0.5448;                        // 对数八度 Δω=ln(1/0.58)
        // Hasselmann 方向展宽: 谱峰处 s≈7 (窄), 高频 s→小 (宽) — 0.35 混合
        // 扁平分量防宽 fan 边缘八度能量归零 (repo spread 混合同义)
        float dth = ((float)i - (n - 1) * 0.5) * 0.55;
        float pF = w / wp;
        float sH = (w <= wp) ? 6.97 * pF * pF * pF * pF
                             : 9.77 / (pF * pF * pF);  // ±2.33-1.69≈±0.64次≈1/pF³·常数
        float dirW = lerp(1.0, pow(abs(cos(dth * 0.5)), 2.0 * clamp(sH, 0.5, 12.0)), 0.65);
        float a = sqrt(max(Sx * dw, 0.0)) * dirW;
        ampRaw[i] = a;
        ampSum += a * a;
    }
    // 归一: Σa²/2 = (0.52·waveHeight)² — 与旧版 (0.42·A0 + 倍频) 观感等能级
    float cN = 0.52 * waveHeight * sqrt(2.0) / max(sqrt(ampSum), 1e-5);

    // 第二遍: 相位/坡度/波高/Jacobian
    [loop] for (int i = 0; i < 10; i++) {
        if (i >= n) break;
        float L = L0 * pow(0.58, (float)i);
        float k = 2.0 * SKY_PI / L;
        float w = sqrt(G_ACC * k * tanh(min(k * DEPTH, 20.0)));
        float A = cN * ampRaw[i];
        float ang = windAng + ((float)i - (n - 1) * 0.5) * 0.55;
        float2 d = float2(cos(ang), sin(ang));
        float lodFade = 1.0 / (1.0 + dist * 0.0016 / L);
        float ph = k * dot(d, xz) - w * t + (float)i * 1.7;
        float s = sin(ph), c = cos(ph);
        ws.h += A * s * lodFade;
        ws.grad += d * (A * k * c) * lodFade;
        // 水平位移 D = -choppy·A·d·cos(ph) 的 Jacobian 分量 (∝ sin(ph))
        float jc = choppy * A * k * s * lodFade;
        ws.jac.x += jc * d.x * d.x;
        ws.jac.y += jc * d.y * d.y;
        ws.jac.z += jc * d.x * d.y;
    }
    return ws;
}

// 程序化细节法线 (高频毛细波, 远距淡出)
float2 detailNormal(float2 xz, float dist) {
    if (waveDetail <= 0.001) return 0.0;
    float fade = exp(-dist * 0.0012) * waveDetail;
    if (fade < 0.01) return 0.0;
    float2 q = xz * 1.15 + windXZ * time * 1.1;
    float e = 0.35;
    // 十一轮降载: 中心采样复用(h0+右/h0+下差分替代三独立) — 省1次fbm4
    float h0 = skFbm2(q, 3, 2.5, 0.55);
    float hx = skFbm2(q + float2(e, 0), 3, 2.5, 0.55);
    float hz = skFbm2(q + float2(0, e), 3, 2.5, 0.55);
    return float2(hx - h0, hz - h0) * (-0.34) * fade;
}

// ----------------------------------------------------------------------------
// FFT 波场采样 (#2100 GodotOceanWaves 移植): 级联位移/法线/泡沫纹理采样。
//   位移 xyz (choppy 水平位移内禀于谱) + 法线 xy 梯度 (slope, 已含坡度修正
//   /(1+|Jxx|)) + 泡沫场 (Jacobian 白帽演化, unpack 端计算)。
//   LOD: 每级联按 tile 尺度距离衰减 (高频细节远处淡出防混叠);
//   法线远场趋平 (Godot: mix(0.015, ns, exp(-dist·0.0175)) 同源)。
// ----------------------------------------------------------------------------
struct FftSum { float h; float2 grad; float foam; };

// 后处理平面无几何位移 (GodotOceanWaves 靠顶点位移显浪, 此处靠法线坡度),
// 物理坡度 (~0.1 @ 14m/s 风) 观感过平 — 视觉坡度增益
#define kFftSlopeGain 5.0

FftSum fftWaves(float2 xz, float dist) {
    FftSum s = { 0.0, float2(0, 0), 0.0 };
    [unroll] for (int c = 0; c < 2; c++) {
        float4 sc = (c == 0) ? r16 : r17;
        float2 uv = xz * sc.xy;
        // 距离LOD: tile 越小 (细节级联) 越早淡出 — 像素足迹 > 波长时丢弃
        float tileLen = 1.0 / max(min(sc.x, sc.y), 1e-6);
        float fade = saturate(1.0 - dist / (tileLen * 55.0));
        if (fade <= 0.0) continue;
        float4 d = fftDispTex.Sample(sampW, float3(uv, (float)c));
        float4 n4 = fftNormTex.Sample(sampW, float3(uv, (float)c));
        s.h += d.y * sc.z * fade;
        s.grad += n4.xy * sc.w * fade;
        s.foam += n4.w * fade;
    }
    // 法线远场趋平 (Godot water.gdshader: 与地形法线混合的等价)
    float flat = lerp(0.015, 1.0, exp(-dist * 0.0175));
    // #2100 波高/陡度滑条生效根修 (#9656: 调节完全无效): 后处理平面无
    // 几何位移, 波高观感完全由法线幅度承担 — 旧链 waveHeight 只进 s.h
    // (SSS 微弱提示) 法线幅度与之无关 = 波高滑条死的根因。
    // 现: 法线幅度 ∝ waveHeight (默认 1.54 基准); choppy 增益带展宽
    // 0.55~1.6 → 0.4~2.4, 联合常数 0.669 使默认 (1.54, 0.98) 增益
    // = 旧 1.579 精确不变 (默认观感字节级等价)
    float hGain = waveHeight / 1.54;
    float cGain = lerp(0.4, 2.4, saturate(choppy)) * 0.669;
    s.grad *= flat * kFftSlopeGain * hGain * cGain;
    return s;
}

// 纯高度采样 (#2100 性能: 岸沫 shoaling 差分只需 .h — fftWaves 全量
// 多取法线/泡沫 2 纹理/级联全白采样)。h 表达式与 fftWaves 严格一致
float fftHeight(float2 xz, float dist) {
    float h = 0.0;
    [unroll] for (int c = 0; c < 2; c++) {
        float4 sc = (c == 0) ? r16 : r17;
        float2 uv = xz * sc.xy;
        float tileLen = 1.0 / max(min(sc.x, sc.y), 1e-6);
        float fade = saturate(1.0 - dist / (tileLen * 55.0));
        if (fade <= 0.0) continue;
        h += fftDispTex.Sample(sampW, float3(uv, (float)c)).y * sc.z * fade;
    }
    return h;
}

// ----------------------------------------------------------------------------
// 云影 (#2100): 与 ps_clouds.hlsl cloudShape 同式复刻 (跨文件同步! ps_clouds
// 改形态时此处必须同步) — 云层密度场逐点对齐可见云。省略细节侵蚀 (仅影响
// 边缘絮化 ~0.18 幅度, 影子场不可见); 常数/阈值/演化与 ps_clouds 完全一致。
// noiseScale=1/900 与 dx11_sky 云CB同值, 此处硬编码。
// ----------------------------------------------------------------------------
float oceanCloudDensity(float3 p) {
    float hf = saturate((p.y - cloudBase) / max(cloudThick, 1.0));
    // 云型高度梯度 (ps_clouds cumulus/SC 混合档近似 — 影子取中档即可)
    float hp = smoothstep(0.02, 0.20, hf) * smoothstep(0.62, 0.48, hf);
    if (hp <= 0.0) return 0.0;
    // #2100 与 ps_clouds cloudShape 同标度: q=p/12500 = 天空端 nq(q_sky·0.48)
    // — 影/云宏场逐点对齐; 旧 900m 域/×4.0 风速已废弃
    float3 q = p - float3(windVX, 0.0, windVZ) * time;
    q *= 1.0 / 12500.0;
    // ALU perlin fbm (bake pf 同频 4/8/16 同权) → base 统计映射
    // (天空 R=wv+pf(1-wv) μ0.885 窄幅); 影子软效果无需纹理级细节
    float shape = skFbm3(q * 4.0, 3, 2.0, 0.5);
    float base = skRemap(shape, 0.30, 0.75, 0.82, 0.95);
    // #2100 wb 全速漂移+演化流形同步 ps_clouds (尺度 ×12500/6000);
    // 演化速率×5 同步 (0.05/0.04), warp 0.8 同步 (b5cb1c12 二分态)
    float2 wq = (p.xz - float2(windVX, windVZ) * time) / 12500.0;
    float2 morph = float2(skFbm2(wq * 1.146 + time * 0.05 * cloudEvolve + 5.2, 2, 2.5, 0.55),
                          skFbm2(wq * 1.146 - time * 0.04 * cloudEvolve + 9.7, 2, 2.5, 0.55)) - 0.44;
    float wb = saturate((skFbm2((wq + morph * 1.66) * 2.50 + 77.7, 2, 2.5, 0.55) - 0.19) * 2.8);
    wb = lerp(wb, 1.0, saturate(cloudCover) * saturate(cloudCover));   // #2100 同 ps_clouds
    float wc = saturate(cloudCover) * wb;
    // 覆盖 remap 参考式同构 (ps_clouds L134-135): presence=base·hp>1-wc
    float d = skRemap(base * hp, 1.0 - wc, 1.0, 0.0, 1.0) * wc;
    if (d <= 0.004) return 0.0;
    d = saturate(d);
    d = pow(d, lerp(1.30, 0.55, hf));
    d = d * d * (3.0 - 2.0 * d);
    return d * cloudDens;
}

// 云影透过率: 水面物理点 (xz, 非 xzW 波域) 沿光路径单采样 Beer (性能: 双采样
// 实测+0.54ms@4K/2080Ti, 单采样减半; 影子是软效果, 位置由 thr/macro 场决定)。
// od = 密度 × 层内路径(thick/Ly) × σE(7/thick, ps_clouds 同源) = d·7/Ly;
// 采样高度 0.35·thick (hp 峰带), 0.9 标定双点平均。
// Ly 下限 0.15: 低角度光斜程封顶 (×47), 物理上掠射光穿云衰减极深。
float lightCloudShadow(float2 xz, float3 L) {
    if (L.y <= 0.02) return 1.0;               // 光在地平线下: 无直射无影
    float Ly = max(L.y, 0.15);
    float3 p0 = float3(xz.x, 0.0, xz.y);
    float d = oceanCloudDensity(p0 + L * ((cloudBase + cloudThick * 0.35) / Ly));
    float occ = exp(-d * 6.3 / Ly);
    // #10112: 低角度光 (夜间月光 Ly≈0.15) 衰减系数 6.3/Ly≈42 → 云影二值化,
    // 云场边界单像素跳变 = 红黑交替高频暗点; 物理上弱掠射光影子浅,
    // 云影调制幅度随 Ly 收敛 (Ly≥0.4 全强度不变)
    return lerp(1.0, occ, saturate(Ly * 2.5));
}

// 交互波梯度 (鼠标/雨/声浪 → 高度场), 返回 (gradXY, height)
// 采样保持与注入端同一映射 (位置精确对齐鼠标 #9630);
// 2texel 步长低通: 雨滴小环被平滑 (密集雨点不撕碎法线场 #9642),
// 鼠标大环保留; 波幅增益 0.056 (#10 加倍)
float3 interactionRipple(float2 iuv) {
    if (rippleOn < 0.5 || rippleStr <= 0.001) return 0.0;
    float asp = aspect;
    float2 hf = imageToHf(iuv, asp);
    float2 tc = saturate(hf);
    // 2texel 对称差分 (#9656十轮: 3texel对点击小环(radius·0.75)过度低通=
    // 点击/hover波在海洋模式被Gerstner主波法线淹没"大概率无效"根因;
    // 2texel保留中频+对称仍低通鱼群微尾流)
    float dt_ = 2.0 / max(rippleRes, 8.0);
    float hP = rippleTex.Sample(samp, saturate(tc + float2(dt_, 0))).r
             - rippleTex.Sample(samp, saturate(tc - float2(dt_, 0))).r;
    float hQ = rippleTex.Sample(samp, saturate(tc + float2(0, dt_))).r
             - rippleTex.Sample(samp, saturate(tc - float2(0, dt_))).r;
    float h0 = rippleTex.Sample(samp, tc).r;
    float2 g = float2(hP, hQ) / (2.0 * dt_);
    // #9656十轮: 增益 0.15→0.55 — 海洋模式交互波只走法线扰动(纯水波模式
    // 还有折射perturbance), 0.15实测点击波不可见; 钳制±1.5防粉碎
    g = clamp(g, float2(-1.5, -1.5), float2(1.5, 1.5));
    // HF空间梯度 → 图片UV空间 (与 ripples ps_render 同反向修正)
    if (asp < 1.0) g.x /= max(asp, 1e-4);
    else           g.y *= asp;
    return float3(g * rippleStr * 0.55, h0);
}

// GGX 高光
float ggxSpec(float3 n, float3 v, float3 l, float rough) {
    float3 h = normalize(v + l);
    float a = max(rough * rough, 1e-4);
    float ndh = max(dot(n, h), 0.0);
    float ndl = max(dot(n, l), 0.0);
    float ndv = max(dot(n, v), 0.0);
    float d = a * a / (SKY_PI * pow(ndh * ndh * (a * a - 1.0) + 1.0, 2.0));
    float k = a * 0.5;
    float gv = ndv / (ndv * (1.0 - k) + k);
    float gl = ndl / (ndl * (1.0 - k) + k);
    return d * gv * gl * saturate(ndl);
}

// 世界点 → 图片UV (虚拟相机逆投影: skImageUVToRay 的反向, SSR 用)
float2 worldToImageUV(float3 P) {
    float3 d = normalize(P - float3(0.0, camH, 0.0));
    float fovH = 2.0 * atan(tan(fovV * 0.5) * max(aspect, 1e-4));
    float yaw = atan2(d.x, d.z);
    float pitch = asin(clamp(d.y, -1.0, 1.0));
    return float2(0.5 + yaw / max(fovH, 1e-4), horizonV - pitch / max(fovV, 1e-4));
}

float4 main(PS_IN i) : SV_Target {
    float4 scene = sceneTex.Sample(samp, i.uv);
    float2 iuv = pixelToImageUV(i.pos.xy);
    if (any(iuv < 0.0) || any(iuv > 1.0)) return scene;

    float m = maskTex.Sample(sampMask, iuv).r;
    if (m < 0.015) return scene;

    // ── #10112三轮(风主令): 天际线是天空的属性, 海洋渲染不理会天际线 ──
    // 海洋几何地平线 = 水面线框 bbox 顶边 (CPU 亚像素精确值, r21.x) —
    // 天空的天际线参数(手动拉深/天池/人工水面高于天际线)不影响海洋,
    // mask 内恒有 rd.y<0: 顶缘处≈0⁻(远海)向下渐陡(近水)。
    // (旧版逐列二分搜索 mask 顶缘做锚: 256² mask texel 量化 → 顶带暗线
    // 位置逐列跳变 = 交界台阶条纹; bbox 顶边无量化)
    float3 rd = skImageUVToRay(iuv, oceanHorizon, fovV, aspect);
    rd.y = min(rd.y, -0.0015);            // 保险钳制 (顶缘软边内 rd.y≈0)
    rd = normalize(rd);

    // ── 水面平面求交 ──
    float t = camH / (-rd.y);             // 距离 (m)
    float2 xz = rd.xz * t;
    // #9734(八轮): 波场采样域按 camH 补偿 — 相机高→世界足迹拉伸会把屏幕
    // 波长观感压缩(调相机离水高=波长联动观感, 风主指示解耦)。基准 4.5m:
    // camH=4.5 时采样域不变(字节等效); dist(LOD/雾化)保持物理距离。
    float2 xzW = xz * (4.5 / max(camH, 0.5));

    // ── 波场法线 ── (#2100: FFT 级联波场优先, Gerstner 计算失败回退)
    float wsH = 0.0;          // 波高 (SSS 用)
    float2 waveGrad = 0.0;    // 波梯度 (泡沫纹理扭曲用)
    float jacProxy = 1.0;     // Jacobian 代理 (Gerstner 回退路径 crest 用)
    float fftFoam = 0.0;      // FFT 泡沫场 (演化累计)
    float3 n = 0.0;
    if (r18.x > 0.5) {
        FftSum fs = fftWaves(xzW, t);
        wsH = fs.h;
        waveGrad = fs.grad;
        fftFoam = fs.foam;
        n = normalize(float3(-fs.grad.x, 1.0, -fs.grad.y));
    } else {
        WaveSum ws = gerstnerWaves(xzW, t);
        // 坡度修正 (#9743 GodotOceanWaves fft_unpack): 水平位移压缩区坡度除以
        // (1+|∂D/∂x|) — 波峰侧面 (位移收敛) 表面变陡的几何修正
        n = normalize(float3(-ws.grad.x / (1.0 + abs(ws.jac.x)), 1.0,
                             -ws.grad.y / (1.0 + abs(ws.jac.y))));
        float2 det = detailNormal(xzW, t);
        n = normalize(float3(n.x + det.x, 1.0, n.z + det.y));
        wsH = ws.h;
        waveGrad = ws.grad;
        jacProxy = (1.0 + ws.jac.x) * (1.0 + ws.jac.y) - ws.jac.z * ws.jac.z;
    }
    float3 rip = interactionRipple(iuv);
    n = normalize(float3(n.x + rip.x, 1.0, n.z + rip.y));

    // ── 云影 (#2100): 直射光(耀斑/SSS)遮挡 — 全局覆盖遮挡 → 逐点云隙光斑。
    //    cloudShadow=0 精确等价旧全局式 (短路跳过采样零成本); 光源随昼夜
    //    切换 (ps_clouds 同源 sunUp 阈值); 采样域=物理水面点 xz (非 xzW 波域)。
    float cloudOcc = lerp(1.0, 0.10, pow(saturate(cloudCover), 0.7));
    if (cloudShadow > 0.001 && cloudCover > 0.003) {
        float sunUpSh = smoothstep(-0.14, 0.04, sunDir.y);
        float3 Lsh = (sunUpSh > 0.5) ? sunDir : moonDir;
        cloudOcc = lerp(cloudOcc, lightCloudShadow(xz, Lsh), saturate(cloudShadow));
    }

    float3 V = -rd;
    float cosV = max(dot(-V, n), 0.0);    // 视线与法线夹角余弦

    // ── #10112三轮: 水线顶带波纹亚像素化根修 (风主: 交界红黑穿插线) ──
    // 海洋视线锚改水面mask顶缘后, 顶带(掠射 cosV≈|rd.y|→0)处波距 ~1km 但
    // 波LOD(lodFade/tile55)衰减不足, 8m 波长屏上 ≈4px = 亚像素条纹, 波峰
    // 透红/波谷背光黑交替。按掠射度把法线幅度与泡沫压平 → 顶带平滑远海
    // 渐入, cosV>0.08 (≈v 顶带以下) 恢复全波 (默认观感不变)
    float crestFade = smoothstep(0.0, 0.08, cosV);
    n = normalize(float3(n.x * crestFade, 1.0, n.z * crestFade));

    // ── 天空环境 (反射回退/环境光/雾色) ──
    float3 hazeCol = skHorizonColor(sunDir, turbidity, moonI, moonColor) * 1.35;

    // ── SSR 平面镜像反射 (#9656三轮重设计: 水线支点镜像+全FB不均匀拉伸) ──
    // 镜面支点=当前列水线 (GPU列向二分搜索 mask 顶缘, mask本就在GPU):
    // 倒影根部 1:1 上下镜像贴合岸物 (旧版绕 horizonV 镜像+tan减半: 支点错+
    // 源压回岸带自身 → 无上下镜像观感, 且源落水区被回退解析天空=平板色带)。
    // 深度方向不均匀拉伸: φ(u)=top·(1-(1-u)^γ), γ=dMax/top → 根部斜率=1(镜像),
    // 近处收敛到图片顶 — 完整FB(天空/云/岸景/粒子)全利用, 无裁切无出界。
    float distFade = 1.0 - exp(-t * 0.0009);        // 远距反射细节收敛
    float3 rrMir = float3(rd.x, -rd.y, rd.z);       // 镜像方向 (解析天空用)
    float3 skyRef = skSkyRadiance(rrMir, sunDir, turbidity, moonI, moonColor) * 1.30;
    // 当前列水线: [0, iuv.y] 二分搜索 mask 顶缘 (mask单调向下填充假设)
    // (#10112三轮: 视线锚已改用 bbox 顶边 r21, 此处仅 SSR 反射支点用)
    float yLo = 0.0, yHi = iuv.y;
    [unroll] for (int k = 0; k < 8; k++) {
        float ym = 0.5 * (yLo + yHi);
        if (maskTex.Sample(sampMask, float2(iuv.x, ym)).r > 0.5) yHi = ym;
        else yLo = ym;
    }
    float waterY = yHi;
    // 波面法线扰动 → uv 偏移: 距水线越远(=近处水面)扰动越大 (根部稳/近处碎
    // =倒影拉丝), 垂直分量额外拉伸产生条状 streak
    float dpt = max(iuv.y - waterY, 0.0);
    float dBelow = saturate(dpt * 2.5);
    float2 wob = float2(n.x, n.z) * (0.55 * dBelow + 0.045);
    float2 wobUV = float2(wob.x * 0.35, wob.y - wob.y * 0.55 * dBelow);
    // 不均匀拉伸映射 (方向不变式, 与水线位置无关): φ=C·u^β, β<1 →
    // 斜率单调递减: 根部压缩窄带(倒影紧贴水线=拉伸小), 底部内容铺开(拉伸大)。
    // C=min(top, s1·dMax/β): 源跨度够小时=完整FB(底部行映射图片顶); 极端
    // 窄水带(top>dMax/β)时源跨度饱和于s1拉伸, 永不出界无钳制条带。
    // (旧版γ=dMax/top同时强求根部1:1+完整FB, top>dMax时数学上被迫凸化=
    // 底部压缩方向翻转 — 参数化伪影非物理, 已废弃)
    float top = max(waterY, 1e-3);                  // 水线上方可用FB高度
    float dMax = max(1.0 - waterY, 1e-3);           // 该列水区高度
    float u = saturate(dpt / dMax);
    const float betaE = 0.60;                       // 拉伸指数(<1: 根压底拉)
    // #9702/#9703: 相机离水高度 = 反射天空露出量 (越高看到的天空越多) —
    // 低相机(0.5m)=岸带镜像窄带为主, 高相机=天空尽量全露 (楔形窄水带也
    // 放开到8·dMax, #9702二改: 6m封顶+0.917系数使大量天空永不可见)。
    // 波场世界足迹(t=camH/-rd.y)与远距雾化同时随高度变化 (3D一致性通道)。
    float satH = saturate((camH - 0.5) / 11.5);
    float C = min(top, dMax * lerp(0.30, 8.0, satH));
    float phi = C * pow(u, betaE);
    float2 suv = float2(iuv.x + wobUV.x, waterY - phi + wobUV.y);
    suv = saturate(suv);
    // 源出画(图片顶/侧缘) → 淡回解析天空
    float edge = smoothstep(0.0, 0.02, suv.x) * smoothstep(1.0, 0.98, suv.x)
               * smoothstep(0.0, 0.03, suv.y);
    // 源行选择: mask水行(含堤岸走道) → sceneTex(海洋pass前的照片原景, 防
    // histTex上帧水反馈回路); 非水行 → histTex(上一帧全特效, 含粒子倒影)
    float wHist = (histOn > 0.5)
        ? (1.0 - smoothstep(0.35, 0.65, maskTex.Sample(sampMask, suv).r)) : 0.0;
    float3 hitCol = lerp(pow(sceneTex.Sample(samp, imageUVToScreenUV(suv)).rgb, 2.2),
                         pow(histTex.Sample(samp, imageUVToScreenUV(suv)).rgb, 2.2),
                         wHist);
    float3 reflCol = lerp(skyRef, hitCol, edge);
    reflCol = lerp(reflCol, skyRef, distFade * 0.35);   // 远处收敛雾化
    // 反射混入水体吸收色 (掠射镜面不至于雪白; 波面粗糙度散射部分反射)
    float3 waterTint = lerp(shallowCol, deepCol, 0.6) * 2.2;
    reflCol *= lerp(float3(1, 1, 1), saturate(waterTint), 0.68) * 0.86;

    // ── 折射: 采原图 + 水深吸收 (近岸清/远深蓝) ──
    // 岸距离分级带 (#9656十七轮v3): 沿 tap 方向线性插值 mask 0.5 穿越点得
    // 岸距离 s(UV) → env=exp(-s·2.2/sfs) 指数衰减贴岸带。十六轮b 的
    // dEdge=max 饱和 shore 把整个检测区 (2·shoreW≈130px 带) 全强度铺白 =
    // 半河白板回归 (实测截图 v17_full)。插值距离分级: 岸线处 env≈1 连续
    // 白水带, s=0.5·sfs 处 ≈0.3 渐隐, 中河无 foam
    float sfs = max(shoreFoamW, 0.004);
    float shoreEnv = 0.0;
    float shoreDist = 1e3;      // 岸距离(UV) — 岸沫破碎带模型用 (#2100)
    if (shoreFoamW > 0.001) {
        // 远场门 (#9656十七轮b): 最外环 (2·sfs) 4 向采样全为水 → 岸在检测
        // 范围外 → 跳过层级搜索 (中河像素占多数: 33 采样砍到 5; 近带全搜)
        bool nearShore = (m < 0.5);      // 像素在 mask 软边 = 水线上
        {
            float2 gd[4] = { float2(0, 1), float2(0, -1), float2(1, 0), float2(-1, 0) };
            [unroll] for (int g = 0; g < 4; g++) {
                float2 uv2 = iuv + gd[g] * (sfs * 2.0);
                float mt2 = maskTex.Sample(sampMask, uv2).r;
                float vt2 = obstOn > 0.5 ? saturate(obstTex.Sample(sampMask, uv2).r) : 0.0;
                if (mt2 * (1.0 - vt2) < 0.5) nearShore = true;
            }
        }
        if (nearShore) {
        // 可见水域 = 水 mask × (1-障碍 mask) (#9634: 岩石/船桥遮挡区显示
        // 原图 → 可见水线是障碍 mask 边缘)。十七轮v3-v5 只测水 mask 边
        // (=岩顶线, debug 截图证实) 且单级 tap 中点插值把水线距离高估
        // 4-8× (est≥0.125 饱和, 水线 env≈0) → 泡沫挂错线且弱不可见。
        // 现: 4方向 × 4级距离层级 (0.25/0.5/1/2·sfs) 找每方向首个穿越
        // tap 与前级线性插值 → 水线 est≈0.125·sfs env≈0.8, 外侧逐级衰减
        float2 dirs[4] = { float2(0, 1), float2(0, -1), float2(1, 0), float2(-1, 0) };
        float lv[4] = { 0.25, 0.5, 1.0, 2.0 };
        [unroll] for (int q = 0; q < 4; q++) {
            float prevM = m, prevD = 0.0;
            [unroll] for (int k = 0; k < 4; k++) {
                float d = sfs * lv[k];
                float mt = maskTex.Sample(sampMask, iuv + dirs[q] * d).r;
                float vt = obstOn > 0.5
                    ? saturate(obstTex.Sample(sampMask, iuv + dirs[q] * d).r) : 0.0;
                float vm = mt * (1.0 - vt);
                if (prevM >= 0.5 && vm < 0.5) {   // 首个穿越: 前级~本级插值
                    float f = saturate((prevM - 0.5) / max(prevM - vm, 1e-3));
                    shoreDist = min(shoreDist, prevD + (d - prevD) * f);
                    break;
                }
                prevM = vm; prevD = d;
            }
        }
        // mask 软边过渡像素 (0.015<m<0.5, 即水线本体): 视为在岸线上 env=1
        shoreEnv = (m < 0.5) ? 1.0 : exp(-shoreDist * 1.6 / sfs);
        }
    }
    float depthN = saturate((1.0 - exp(-t * 0.0012)) * (1.0 - shoreEnv * 0.8) + deepMixBias);
    // 清澈度全链 (#9656三轮: 低清澈=浑浊 → 水体更暗): ①低清澈强制深水
    // 吸收主导 ②散射按清澈度压暗 (旧版反向混入亮雾色=越浑越亮的根因)
    depthN = max(depthN, (1.0 - clarity) * 0.75);
    float depthAbs = depthN * (1.0 - clarity * 0.95);
    float2 refrOff = n.xz * (0.028 * refrStr) * (1.0 - distFade)
                   * (0.6 + 0.9 * (1.0 - clarity));
    float2 refrUV = saturate(iuv + refrOff);
    // 折射越界门控 (#9656十七轮): 波动偏移把近岸采样点推过水线 → 采到
    // 草地/岩石当"水底" = 贴岸白绿色"沙洲"伪影 (实测全图)。
    // #风主十五轮 岸边静态模糊带根修: 旧版 keep→0 完全退回无偏移 UV =
    // 岸带折射静止 = 静态模糊带 (实测时序方差: 岸下 40px 带静态 22%)。
    // 现: 偏移岸法向分量按 keep 衰减 (不越水线, 无沙洲伪影), 切向分量
    // 保留 (沿岸折射波动动态) — 岸带水体持续晃动
    {
        float mRefr = maskTex.Sample(sampMask, refrUV).r;
        if (obstOn > 0.5)
            mRefr *= 1.0 - saturate(obstTex.Sample(sampMask, refrUV).r);
        float keep = smoothstep(0.25, 0.60, mRefr);
        float2 dR = refrUV - iuv;
        if (keep < 0.999 && dot(dR, dR) > 1e-9) {
            // 岸法向 = ∇mask (mask 岸0→水1, 梯度指向水内)
            float e = 1.5 / max(screenSize.x, 1.0);
            float mRx = maskTex.Sample(sampMask, iuv + float2(e, 0)).r;
            float mRy = maskTex.Sample(sampMask, iuv + float2(0, e)).r;
            if (obstOn > 0.5) {
                mRx *= 1.0 - saturate(obstTex.Sample(sampMask, iuv + float2(e, 0)).r);
                mRy *= 1.0 - saturate(obstTex.Sample(sampMask, iuv + float2(0, e)).r);
            }
            float2 g = float2(mRx - m, mRy - m);
            float gl = length(g);
            if (gl > 1e-4) {
                float2 nShore = g / gl;
                float dN = dot(dR, nShore);
                float2 dT = dR - nShore * dN;            // 切向 (沿岸)
                refrUV = saturate(iuv + dT + nShore * dN * keep);
            } else {
                refrUV = saturate(iuv + dR * max(keep, 0.30));
            }
        }
    }
    float3 bottom = pow(sceneTex.Sample(samp, imageUVToScreenUV(refrUV)).rgb, 2.2);
    // 水下粒子层 (#9657): 折射底部合成粒子overlay — 鱼群经波浪折射+水体
    // 吸收染色呈现水下观感 (overlay已合成于海洋之下, 此处为折射采样源);
    // alpha平滑门槛: 剔除GL FBO背景的低alpha噪声底, 只合成实体精灵
    // (鱼/涟漪环); 画外/无粒子时 alpha=0 零影响
    float4 pov = 0.0;
    float pa = 0.0;
    {
        float2 sp = imageUVToScreenUV(refrUV) * screenSize;      // 窗口像素
        float2 puv = (sp - partOrig) / max(partSize, float2(1.0, 1.0));
        if (partFlip > 0.5) puv.y = 1.0 - puv.y;   // interop纹理上下翻转
        pov = partTex.Sample(samp, saturate(puv));
        pa = smoothstep(0.18, 0.45, pov.a);        // 背景低alpha噪声→0 (软粒子边缘保留)
        bottom = lerp(bottom, pow(pov.rgb, 2.2), pa);
    }
    float3 absorb = lerp(shallowCol, deepCol, depthN);
    // #9656五轮: 清澈度单调变暗链 — 旧版散射色由用户深水色主导, 深水色亮于
    // 照片底色时"越浑越亮"(散射替换了更暗的照片底); 现: 浑浊加深吸收色
    // (平方压暗) + 散射亮度按清澈度单调缩放 → 低清澈恒更暗
    absorb = lerp(absorb, absorb * absorb * 2.4, (1.0 - clarity) * 0.65);
    float3 scatter = absorb * (0.35 + 0.65 * lerp(1.0, dayF, 0.8));
    // #9656十八轮: 散射×0.85 去艳 (黄金参数 clarity0.75 下水体青蓝过艳,
    // 取证图 refrCol 主导层确认; 真实城市河=灰绿低饱和)
    scatter *= 0.38 + 0.62 * clarity;  // 浑浊吸光: 清澈度→水体亮度单调 (#9656五轮)
    scatter *= 0.85;
    float3 refrCol = lerp(bottom * lerp(1.0, absorb * 2.6, 0.42), scatter,
                          saturate(depthAbs));
    // 云影直射分量 (#2100): 水体散射/透射的水底受光被云遮挡压暗 — 天空环境
    // 光与镜面反射(映的是天空)不受影 (物理: 影下暗斑在深水区最明显, 掠射
    // 反射主导区不可见)。太阳约占水体受照 55%, 影下沉暗不死黑
    refrCol *= lerp(1.0, lerp(1.0, cloudOcc, 0.55), saturate(cloudShadow))
             * lerp(1.0, saturate(depthAbs) * 0.75 + 0.25, saturate(cloudShadow));

    // ── Atlas SSS 透光 (#9743 GodotOceanWaves water.gdshader 同源):
    //    背光侧浪峰水体透光发绿 — 浪高偏置×(光逆视)⁴×(掠射光)³ + 近场
    //    视角项; 色向 (0.9,1.15,0.85) 绿偏 (浅水色调制)。清澈度门控:
    //    浑浊水不透光 ──
    {
        float occlS = cloudOcc;   // 云影调制 (#2100)
        float sssH = 0.60 * max(0.0, wsH + waveHeight * 0.35)
                   * pow(max(dot(sunDir, -V), 0.0), 4.0)
                   * pow(0.5 - 0.5 * dot(sunDir, n), 3.0);
        float sssNear = 0.5 * cosV * cosV;
        refrCol += lerp(shallowCol, shallowCol * float3(0.90, 1.15, 0.85), 0.60)
                 * (sssH + sssNear * 0.30) * sunColor * occlS * clarity
                 * smoothstep(-0.04, 0.03, sunDir.y) * 0.90;
    }

    // ── Fresnel (Schlick基准+艺术增益): #10112三轮 — 海洋视线锚改水面mask
    //    顶缘后, 顶带 cosV≈0 旧式 F→1 = 掠射天空镜像铺满水线以下(星星/云
    //    倒映成"天空延伸到水面下方"); 压低基准+幅度让折射透底主导
    //    (水面线框内="透原图的水"观感, 反射成点缀), reflStr 仍可调观感 ──
    float F = 0.02 + 0.16 * pow(1.0 - cosV, 5.0);
    F = saturate(F * reflStr * 0.95);

    // ── 太阳/月亮 GGX 耀斑: 高光用平滑法线 (细节波/交互波减半 —
    //    毛细波高光收敛为耀道而非满屏散斑); 远距海面更平滑。
    //    云遮挡: 覆盖率高时直射光被云层散射, 耀斑按覆盖度衰减
    //    (暴风雨 cov=1 → ×0.10, 阴天 0.95 → ×0.15, 多云 0.58 → ×0.40) ──
    // #2100 云影: cloudOcc 已含逐点光斑调制 (cloudShadow=0 时=旧全局式)
    float occl = cloudOcc;
    float3 nSpec = normalize(float3(n.x - rip.x * 0.35, 1.0,
                                    n.z - rip.y * 0.35));
    // 近场粗糙下限 0.15: GGX D 峰 1/(π·α²), α<0.02 时逐像素尖峰成散斑;
    // 远场抬升 0.33 → 耀道展宽连贯
    float rough = lerp(0.15, 0.33, 1.0 - distFade);
    // 增益 0.3 (#9656二轮-7: 过强减半; 默认值已降至0.2): 高光锥内白色
    // 耀点稀疏分布 (水面主体保持深色), 过高会让亮区覆盖>25%像元成乳白汤
    float3 spec = sunColor * ggxSpec(nSpec, V, sunDir, rough) * sunGlitter * 0.3
                * smoothstep(-0.04, 0.03, sunDir.y) * occl;
    spec += moonColor * moonI * ggxSpec(nSpec, V, moonDir, rough + 0.05)
          * sunGlitter * 0.22 * occl;
    spec = min(spec, float3(5.5, 5.5, 5.5));   // HDR 软帽 (ACES 后≈纯白)

    // ── 泡沫: 浪尖白帽 + 岸边 + 交互波 (雨/声浪) ──
    // #9750 十五轮D 重做 (风主: "岸边泡沫只是白色硬边；应是泡沫区域内
    // worley 噪生成的不规则白沫，随波纹扭曲变形")。
    // 取证 (tod24/cov0.03/waveHeight0.4, 截图 720-880 带): 41% 像素亮度>120
    // 且 0% 与原图相近 → 白沫由 shader 铺满水面。三重根因:
    // ①whitecap 阈值 smoothstep(0.30,-0.15, J-0.82): 基线 J≈1.0 时 x=0.18
    //   已输出 0.16 = 全水面常驻白沫地板; 波谷相 J<1 冲到 0.9 = 整片白斑,
    //   白斑边界 = J 跨阈值的陡坡 ("白色硬边")。Jacobian 物理 (fft_unpack):
    //   波面**自折叠** J→0 才起沫 → 现阈值 J≤0.46 满幅 / J≥0.72 零。
    // ②岸带 0.30 常量底 × env 硬边界 = 沿岸实心白带 (纯白硬边)。现: 零常量
    //   底, 幅度全部由 worley 斑块场驱动 = 不规则白沫斑块。
    // ③worley 门控与幅度分离: 斑块场双频 (大团块 + 细碎) 在**波变形 UV**
    //   (Gerstner 梯度 + 交互波法线扭曲) 采样 → 白沫贴波形扭曲流动。
    // 泡沫是反照率混合 (Atlas/GodotOceanWaves: ALBEDO=mix(water,foam,f)),
    // 上限 0.85 防纯白板; 夜间光照系数下调 (旧 0.55 底在 tod24 泡沫≈194/255)。
    // worley 采样块 — #2100风主令: FFT 路径泡沫全改 Jacobian 场
    // (worley 固定网格细胞 = "固定圆形菌斑"根因), 仅 Gerstner 回退路径
    // 采样 (回退无 FFT 泡沫场, worley 是必要代理); FFT 省 4 次采样
    float wMix = 0.0; float patchW = 0.0;
    if (r18.x <= 0.5) {
        // #9656三改: Gerstner 梯度解析低频, 扭曲 worley 天然平滑
        float2 fuv = xzW * 0.55 + rip.xy * 0.05 + waveGrad * 1.15;
        fuv -= windXZ * time * 0.025;              // 慢漂沿+风向 (与云/浪一致)
        // SampleLevel mip0: 泡沫斑块需锐利特征 (mip 平均退化成 0.5 灰)
        float wR = worleyTex.SampleLevel(sampW, fuv, 0).r;
        float wG = worleyTex.SampleLevel(sampW, fuv * 2.31 + float2(0.37, 0.71), 0).g;
        float wA = worleyTex.SampleLevel(sampW, fuv * 0.77 + float2(0.11, 0.53), 0).a;
        float tt = abs(frac(time * 0.05) * 2.0 - 1.0);   // ~20s 慢乒乓双相位
        wMix = lerp(wR * 0.55 + wG * 0.45,
                    wA * 0.55 + wG * 0.45, tt * 0.5);
        // 门限按真实 worley 1-d 分布 (P50≈0.55 P75≈0.66 P90≈0.75)
        float patch = smoothstep(0.60, 0.80, wMix);
        float patchFine = smoothstep(0.66, 0.84, wG);
        float feather = smoothstep(0.35, 0.60,
                                   worleyTex.SampleLevel(sampW, xzW * 0.22, 0).r);
        patchW = (0.60 * patch + 0.40 * patchFine) * lerp(0.55, 1.0, feather);
    }

    // 程序化碎浪纹理 (#2100 泡沫质感根修, 风主#9656 "浪尖纯白像素块"):
    // FFT Jacobian 场 256² 分辨率不足 + 岸边浅水值普遍低 → 泡沫无细节
    // 呈块状/纯色带。细尺度翻滚 (0.9m) + 中尺度团簇 (4m) 提供像素级
    // 斑驳, 乘性调制 crest/岸沫/雨沫 (白帽边缘絮化)
    float2 fuvF = xzW * 1.1 + rip.xy * 0.06 - windXZ * time * 0.02;
    float fineTex = skFbm2(fuvF, 2, 2.5, 0.55);
    float midTex = skFbm2(fuvF * 0.22 + 3.7, 2, 2.5, 0.55);
    // #2100 泡沫纹理动态增强 (风主: 泡沫无细节纹理只有均匀纯白): skFbm2
    // 输出 σ≈0.1 → lerp(0.5,1.0) 调制仅 ±7% = 纹理天生不足。对比拉伸×2.8
    // 后 grain 动态 0.19~1.0 (5:1), 像素级簇状明暗可读
    float fineC = saturate((fineTex - 0.44) * 2.8 + 0.5);
    float midC = saturate((midTex - 0.44) * 2.8 + 0.5);
    float foamGrain = lerp(0.38, 1.0, fineC) * lerp(0.55, 1.0, midC);

    // 白帽 (#2100 FFT: Jacobian 白帽泡沫场 — unpack 端 J=(1+Jxx)(1+Jzz)-Jxz²
    // 演化累计, 渲染端 Godot 公式 smoothstep(0,1,foam·0.75)·exp(-d·0.0075));
    // #2100 浪尖纯白像素块根修: 旧 smoothstep(0.42,1.0) 陡坎把 256² FFT RT
    // 场二值化 (参考 Godot water.gdshader L86 = smoothstep(0,1,f·0.75)
    // 0 起软渐入, 无阈坎) — 改参考原式, 白帽灰白连续渐入 ×foamGrain 絮化
    float crest = (r18.x > 0.5)
        ? smoothstep(0.0, 1.0, fftFoam * 0.75) * exp(-t * 0.0075) * foamGrain
        : smoothstep(0.46, 0.24, jacProxy) * patchW * 0.85
          * saturate(1.0 - distFade * 0.6);
    crest *= lerp(0.40, 1.0, dayF);
    crest *= 0.1;   // #9836 风主: 浪尖泡沫概率x0.5 (累计0.2x0.5=0.1)

    // ── 岸边泡沫 (#2100风主令: 删worley"固定圆形菌斑", FFT路径纹理改
    //    Jacobian演化场对齐 GodotOceanWaves: foam=texture(foam).r 连续
    //    泡沫量+smoothstep(0,1,foam·0.75), 无固定网格 = 无菌斑;
    //    岸带保留 shoreEnv 距离带 + 涌浪推进; Gerstner 回退无 FFT 泡沫
    //    场, 保留 worley 代理) ──
    float along = xzW.x * 0.55 + xzW.y * 0.85;      // 沿岸向坐标(近似平行岸线)
    float surgePh = time * 1.6 - shoreEnv * 6.0
                  + sin(along * 0.60 + time * 0.11) * 2.2;  // 错相: 弧形波头
    float pulse = pow(saturate(surgePh * 0.5 + 0.5), 2.0);  // 0→1→0 拍岸推进
    float shoreFoam; float rainFoam;
    if (r18.x > 0.5) {
        // ── #9833 岸沫=水面高度差自然形成 (风主令: 删人工范围带) ──
        // 物理链: 浅水 shoaling (波高∝1/√水深; shoreEnv 距岸指数=水深
        // 代理 → 岸边波高增益) → 波陡 |∇h| 增大 → 浪头破碎起沫。
        // 无人工边界 — 泡沫范围=物理涌现 (岸边浅水自然密集/河心稀疏),
        // shoreFoamWidth 滑条=浅水区宽度 (shoal 增益范围); 涌浪波群
        // 节奏仍调制幅度 (拍岸呼吸感)
        float jFoam = saturate(fftFoam * 0.9 + max(-rip.z, 0.0) * 1.6);
        float foamTex = smoothstep(0.0, 1.0, jFoam * 0.75) * foamGrain;
        // #9833 泡沫双源: 主源=演化Jacobian场 (量级已验证) ×2.2 覆盖增益
        // (岸沫概率增强); 增强源=波陡 (浅水 shoaling 增益, 岸边浪头物理
        // 增强) — 阈值0.25定标未验(位移场量级未知)只作增量不作主源
        float2 e = float2(2.2, 0.0);
        float hX = fftHeight(xzW + e, t);      // #2100 纯高度 (省 norm/foam 采样)
        float hY = fftHeight(xzW + e.yx, t);
        float shoal = 1.0 + shoreEnv * 1.6;
        float steep = length(float2(hX - wsH, hY - wsH)) / e.x * shoal;
        float breakF = smoothstep(0.25, 0.60, steep);
        surgePh += (fineTex - 0.5) * 3.5;       // 湍流弯折波头
        float waveGrp = pow(saturate(0.5 + 0.5 * sin(surgePh)), 1.5);
        float pulseK = lerp(0.45, 1.0, waveGrp);
        // #9836 岸/心泡沫比例二调 (风主: 差异不够, 基础上岸边x5浪尖x0.5):
        // 贴岸 5→25 (几乎必然起沫) / 河心浪尖 0.2→0.1, 指数过渡
        // #9888 岸沫内侧硬边界根修: 旧 lerp(0.1,25,sat(env·1.4)) 线性ramp —
        // shoreEnv 在检测半径 2·sfs 处悬崖 (0.041→0), 线性斜率把 0.041 跳变
        // 放大成 locK 1.53→0.1 (15×) = 沿岸平行硬边; 且中段斜率 24.9·1.4
        // 过陡。对数ramp 0.1·250^sat: 端点不变 (水线25/远场0.1/贴岸饱和区
        // env≥0.714 恒25 同旧), 悬崖处仅 1.38×, 内缘渐隐宽 ~0.5·sfs 软过渡
        float locK = 0.1 * pow(250.0, saturate(shoreEnv * 1.4));
        shoreFoam = saturate(jFoam * locK + breakF) * pulseK * foamTex
                  * exp(-t * 0.0075);
        // 雨沫: 强凹陷 × Jacobian纹理 (原 worley patchW = 菌斑源之一)
        // 雨沫: 强凹陷 × Jacobian纹理 (原 worley patchW = 菌斑源之一);
        // #2100 触发收紧 (0.16→0.28): choppy 高陡度下 -rip.z 深凹陷遍地
        // → 白斑满河面 (foamAmt=1.74 放大后过曝)
        rainFoam = smoothstep(0.28, 0.52, -rip.z) * saturate(fftFoam * 1.3)
                 * foamGrain * 0.7;
    } else {
        // Gerstner 回退: worley 代理纹理 (无 FFT 泡沫场可用)
        float2 fuvG = xzW * 0.55 + rip.xy * 0.05 + waveGrad * 1.15
                    - windXZ * time * 0.025;
        float fineW = worleyTex.SampleLevel(sampW, fuvG * 2.31 + float2(0.37, 0.71), 0).g;
        float foamTex = saturate((wMix * 0.55 + fineW * 0.45 - 0.28) * 2.6);
        float rag = worleyTex.SampleLevel(sampW, float2(along * 0.30, shoreEnv * 2.5), 0).b;
        float band = shoreEnv * (0.60 + 0.40 * rag);
        shoreFoam = band * (0.45 + 0.55 * pulse)
                * (0.30 + 0.70 * foamTex) * 0.5;
        // 增益 0.5: 总链 ×foamAmt(风主1.74)=0.87 峰值 — 钳位 0.85 只在
        // pulse+纹理双峰触发, 纹理变化不被削平
        rainFoam = smoothstep(0.16, 0.45, -rip.z) * patchW;
    }
    // #9766: crest 不再 ×foamAmt — 白帽量已由演化端 foamAmount 控制;
    // foamAmt 只调岸沫(UI 语义直观)
    // #2100 泡沫参考直译 (#9656 均匀纯白, 风主: 修了个寂寞): 历版 min(0.85)
    // 平顶cap / smoothstep塑形 / 软钳三层都在截断纹理动态 — foamAmt≈2 时
    // 中间调全被推过截断点 = 均匀纯白。参考 water.gdshader: ALBEDO=mix(
    // water, foam, smoothstep(0,1,j·0.75)) 无 cap 无放大, 场值直接承载。
    // saturate 自然饱和: 峰 1.0=真实泡沫白, 中低值 0.2~0.8 纹理全程可读
    // #9827 细密气泡 (风主六轮: 虫卵状固定排布→细密不规则): 世界域 fbm
    // 分形碎粒 + 屏幕导数定频 — ddx/ddy 算 xzW/px 比, 特征恒 ~3px:
    // 世界锚定随波流动 (非贴屏), 任何距离细密度一致, fbm 多octave 碎粒
    // = 不规则分形 (无圆形轮廓无网格排布)
    float2 dxw = ddx(xzW), dyw = ddy(xzW);
    float wpp = max(length(dxw), length(dyw));
    wpp = max(wpp, 1e-4);
    float2 buv2 = (xzW - windXZ * time * 0.03 + rip.xy * 0.15) / (3.0 * wpp);
    float n1 = skFbm2(buv2, 2, 2.2, 0.55);
    float n2 = skFbm2(buv2 * 2.7 + 4.4, 2, 2.2, 0.55);
    float grains = n1 * 0.65 + n2 * 0.35;
    float foam = saturate(crest + shoreFoam * foamAmt + rainFoam)
               * lerp(0.42, 1.0, saturate((grains - 0.34) * 2.8));
    foam *= crestFade;   // #10112: 顶带泡沫同步压平 (白沫亚像素化同条纹源)

    // ── 合成 (线性) ──
    float3 col = lerp(refrCol, reflCol, F);
    // 滑条观感"无反应"; 泡沫/耀斑/闪电除外, 水体(折射+反射)按(1-c)²单调
    // 压暗 — c=1 字节等价旧版, c=0.45(风主档)≈-14%, c=0.05≈-41%)
    col *= 1.0 - 0.45 * (1.0 - clarity) * (1.0 - clarity);
    // 掠射水下透出补偿 (#9657续): 鱼群栖息于视野中心带 = 掠射水面, 那里
    // Fresnel F≈1 关闭折射通路 → 鱼完全不可见。真实浅水湖远看仍见鱼(散射
    // 透光), 按反射强度补一份吸收染色的粒子色, 泡沫/太阳耀斑在其上覆盖 =
    // 水下观感; 陡视角(F<0.12)不叠加避免双重显示, 远距收敛避免雾区显形
    {
        float grazing = pa * saturate(F - 0.12) * 0.42 * (1.0 - distFade * 0.7);
        col = lerp(col, pow(pov.rgb, 2.2), grazing);
    }
    col += spec;
    // 闪电打光 (#9632): 环境天光瞬提 + 镜面反射分量随掠射角增强 (闪光海道)
    // #9656五轮: ×0.3 (风主: 非天空区域闪光过亮 — 0.30基准下水域打光仍刺眼)
    col += hazeCol * flashI * 0.5 + reflCol * flashI * F * 0.65;
    // 泡沫色: 白色漫反射 (foam 是反照率混合且封顶 0.85, 不再纯白)
    // 泡沫色 (#2100 参考对齐): GodotOceanWaves foam_color=(0.73,0.67,0.62)
    // 暖灰 — 旧 (0.92,0.95,1.0) 冷白 = "纯白板"感
    // #9888 (风主: 海洋泡沫在晚上亮度太高, 应跟随整体光照): 旧夜间恒
    // ×0.60 底 (暖灰 60% 常量分量不随光照) = 夜间泡沫自发光。改 ps_sky
    // sceneLight 同源曲线: 夜 0.14+0.06·moonI / 风暴 0.52, 白天恒等零回归
    float foamStormF = smoothstep(0.55, 1.0, cloudCover);
    float foamLitK = lerp(1.0, 0.14 + 0.06 * moonI, 1.0 - dayF)
                   * lerp(1.0, 0.52, foamStormF);
    float3 foamCol = lerp(hazeCol, float3(0.73, 0.67, 0.62), 0.60) * foamLitK;
    col = lerp(col, foamCol, saturate(foam));

    // ── 大气透视 (远海混入地平线雾) ──
    float aero = 1.0 - exp(-t * 0.00012 * (1.0 + fogDensity * 5.0));
    col = lerp(col, hazeCol, saturate(aero));

    // ── 色调映射 → 显示空间, mask 边缘柔性融合 ──
    float3 oceanDisp = skTonemap(max(col, 0.0), exposure);
    oceanDisp += skDither(i.pos.xy) / 255.0;
    // #2100 越界根修 (#9656 海洋超出mask边界+外侧硬边界): 旧上限 0.90 →
    // smoothstep(0.5-0.9, 0.5+0.9)=(-0.4,1.4) 区间跨 0 — mask 外 mBlur=0
    // 处 blend=0.125≠0 (旧注释"恒0"错误) = 12.5% 海洋溢出线框外+边界跳变。
    // 上限 0.49 (<0.5): mBlur=0 处 blend 精确 0, 零溢出; 过渡带=整个 mBlur
    // 软边区 (mask 边缘 ~10px RT 软边+blur), edgeFade 滑条仍控带宽
    // #9837 浓沫下边界融合强化 (#9656 泡沫更明显后越界/硬边放大): 浓沫
    // ×25 使 mask 边缘截止扎眼 — ①blur 0.045→0.08 (过渡带 45→80px)
    // ②blend 不对称: smoothstep(0.50, 0.88) 只在多边形内侧渐入, 边缘处
    // blend=0 (泡沫向内退让, 外侧精确零溢出)
    // #9656五轮(风主: 岸边64px静态模糊带+edgeFade=0应硬边界): 旧版 blur
    // 半径固定 0.08 (80px) + bandLo 只挪起点 → edgeFade=0 时 mBlur 0.50→0.88
    // 值域跨度仍对应 ~64px 混合带 (=岸下静态模糊带宽来源), 且 edgeFade=1
    // 反而更窄 = 与 ps_sky bandW 语义相反。现对齐天空语义: blur 半径由
    // edgeFade 直接控制 (0→4px≈硬边界仅盖 mask 自带软边 / 1→80px 宽融合),
    // 过渡上界同步 (窄档 [0.50,0.62]≈2px / 宽档 [0.50,0.88] 保持旧观感);
    // 下界 0.50 不变: mBlur<0.5 (mask 外) blend=0 外侧零溢出语义保留
    float blurR = lerp(0.004, 0.08, saturate(edgeFade));
    float mBlur = skMaskBlur(maskTex, sampMask, iuv, blurR);
    float bandHi = lerp(0.62, 0.88, saturate(edgeFade));
    float blend = smoothstep(0.50, bandHi, mBlur);

    // ── #10112 水面/海洋优先级高于天空 — 遮挡关系shader内动态判定
    //    (mask层不跨槽挖除): 天空mask覆盖处 = 天空线框∩水面线框重叠带,
    //    海洋不做边缘渐入, blend 直接提到天空覆盖度 → 重叠带全遮盖。
    //    边缘融合带(内侧 ~blurR) 透露的背景是 sceneTex = 天空pass已渲染
    //    输出(天空pass在本pass之前完整渲染其线框), 不再露出 sceneG 原图
    //    底色。几何边缘外 (mBlur<0.5) 门=0: 外侧零溢出语义不变;
    //    障碍遮挡在其后相乘: 前景物(船桥/岸景)优先级仍高于水面 ──
    if (skyOn > 0.5) {
        float skyCov = saturate(skyMaskTex.Sample(sampMask, iuv).r);
        blend = max(blend, skyCov * smoothstep(0.4995, 0.5005, mBlur));
    }

    // ── 障碍遮挡 (#9634): 前景物体(船桥/岸景/栏杆 Prop/Face/Ornament线框)
    //    在水面线框内时其轮廓保留原图 — 与天空同一套 Obstacle mask ──
    if (obstOn > 0.5) {
        float ob = saturate(obstTex.Sample(sampMask, iuv).r);
        blend *= (1.0 - ob);
    }
    // #风主十五轮: 混合带原图分量动态化 — mask 软边区 lerp(原图, 海洋)
    // 中原图占比 (1-blend) 是静态照片水 = 贴岸静态残留;连续波纹亮度调制
    // ±18% (fbm 流动) → 过渡带整体持续晃动 (焦散网纹方案已删 — 白天
    // 全海细网状高亮副作用)
    float wobC = skFbm2(xzW * 1.4 + windXZ * time * 1.8, 2, 2.4, 0.55) - 0.5;
    float3 sceneDyn = scene.rgb * (1.0 + wobC * 0.18 * (0.30 + 0.70 * dayF));
    return float4(lerp(sceneDyn, oceanDisp, blend), scene.a);
}
