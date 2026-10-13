// ============================================================================
// ocean_shared.inc.hlsl — 海洋 pass 公共声明 + BSDF 核心 (#2180)
//
// ps_ocean.hlsl (全屏 ray-plane 入口) 与 ps_ocean_grid.hlsl (3D 网格几何入口)
// 共用: cbuffer / 纹理 / 采样器 / Gerstner / FFT波场 / 云影 / SSR / BSDF 整链。
// shaderMgr #include 展开, 路径相对 res/shaders。
//
// 两入口唯一差异 = 采样坐标来源 + FFT视觉增益:
//   全屏入口: iuv→ray-plane求交得 (xzW,t,rd); FFT法线带视觉坡度增益×5 (平面
//     无几何位移, 观感全靠法线 — 既观保留)
//   网格入口: VS 真·顶点位移 (参考 water.gdshader vertex() 直译), PS 增益
//     物理直出 (=1, 禁止弄虚作假); iuv/xzW/t/rd 由 VS 投影链给出
// ----------------------------------------------------------------------------
#include "hlsl/common/sky_common.hlsl"

cbuffer CB : register(b0) {
    float4 r0;   // xy=imageCenter(DX像素), zw=imageDisp(DX像素)
    float4 r1;   // xy=cosSin, z=horizonV, w=fovV(弧度)
    float4 r2;   // x=aspect, y=time(秒), z=camHeight(m), w=exposure
    float4 r3;   // xy=风Worldxz(单位向量), z=waveHeight(m), w=waveLength(m)
    float4 r4;   // x=choppy, y=waveDetail, z=waveSpeed, w=reflStr
    float4 r5;   // x=refrStr, y=clarity, z=foamAmt, w=sunGlitter
    float4 r6;   // xyz=shallowColor, w=deepMixBias
    float4 r7;   // xyz=deepColor, w=shoreSlope(tan 岸边坡度 #10150)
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
    float4 r18;  // x=fftOn, y=normalStr, z=skyOn(#10112天空mask有效), w=wireOn(#2180网格线框pass标志) (#2100)
    float4 r19;  // x=云影强度, y=cloudBase, z=cloudThick, w=cloudEvolve (#2100云影)
    float4 r20;  // xy=云风m/s世界xz, z=cloudDensity, w=保留 (#2100云影)
    float4 r21;  // x=oceanHorizon 水面线框bbox顶边=海洋几何地平线 (#10112)
    float4 r22;  // #2180 网格pass: xy=clipmap原点世界xz, z=gridOn(本入口恒1), w=保留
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
#define shoreSlope   r7.w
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
#define camXZ        r22.xy   // #2180 网格原点=虚拟眼正下方世界xz (全屏入口=0,0)

static const float G_ACC = 9.81;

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
// Gerstner 波列 — #9743 GodotOceanWaves 移植 (全屏回退路径用): TMA/JONSWAP
// 谱形八度振幅 + Hasselmann 方向权重 + 有限水深色散, D=6m。返回坡度/波高/
// Jacobian 分量。LOD: 远距高频衰减。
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

    float ampRaw[10];
    float ampSum = 0.0;
    [loop] for (int i = 0; i < 10; i++) {
        ampRaw[i] = 0.0;
        if (i >= n) break;
        float L = L0 * pow(0.58, (float)i);
        float k = 2.0 * SKY_PI / L;
        float w = sqrt(G_ACC * k * tanh(min(k * DEPTH, 20.0)));
        float sig = (w <= wp) ? 0.07 : 0.09;
        float dw_n = (w - wp) / (sig * wp);
        float q = wp / w;
        float q2 = q * q;
        float Sx = exp(-1.25 * q2 * q2 - 1.1939 * exp(-0.5 * dw_n * dw_n))
                 / (w * w * w * w);
        float dw = w * 0.5448;
        float dth = ((float)i - (n - 1) * 0.5) * 0.55;
        float pF = w / wp;
        float sH = (w <= wp) ? 6.97 * pF * pF * pF * pF
                             : 9.77 / (pF * pF * pF);
        float dirW = lerp(1.0, pow(abs(cos(dth * 0.5)), 2.0 * clamp(sH, 0.5, 12.0)), 0.65);
        float a = sqrt(max(Sx * dw, 0.0)) * dirW;
        ampRaw[i] = a;
        ampSum += a * a;
    }
    float cN = 0.52 * waveHeight * sqrt(2.0) / max(sqrt(ampSum), 1e-5);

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
    float fade = exp(-dist * 0.0012 / (camH / 4.5)) * waveDetail;   // #10150 ×kW
    if (fade < 0.01) return 0.0;
    float2 q = xz * 1.15 + windXZ * time * 1.1;
    float e = 0.35;
    float h0 = skFbm2(q, 3, 2.5, 0.55);
    float hx = skFbm2(q + float2(e, 0), 3, 2.5, 0.55);
    float hz = skFbm2(q + float2(0, e), 3, 2.5, 0.55);
    return float2(hx - h0, hz - h0) * (-0.34) * fade;
}

// ----------------------------------------------------------------------------
// FFT 波场采样 (#2100 GodotOceanWaves 移植): 级联位移/法线/泡沫纹理采样。
//   位移 xyz + 法线 xy 梯度 + 泡沫场。LOD: 每级联按 tile 尺度距离衰减。
// #2180: slopeGain/hGain/cGain 参数化 — 全屏入口 (平面无几何位移, 观感全由
// 法线承担): 视觉坡度增益×5 + waveHeight/1.54 + choppy带0.669 (既观字节
// 等价); 网格入口 (顶点位移显浪, 参考 vertex()+NORMAL 链): 全=1.0 物理直出。
// flat (远场法线趋平 lerp(0.015,ns,exp(-d·0.0175))) = 参考同源, 两入口保留。
// ----------------------------------------------------------------------------
struct FftSum { float h; float2 grad; float foam; };

FftSum fftWavesG(float2 xz, float dist,
                 float slopeGain, float hGainBase, float cGainBase) {
    FftSum s = { 0.0, float2(0, 0), 0.0 };
    [unroll] for (int c = 0; c < 2; c++) {
        float4 sc = (c == 0) ? r16 : r17;
        float2 uv = xz * sc.xy;
        float tileLen = 1.0 / max(min(sc.x, sc.y), 1e-6);
        float fade = saturate(1.0 - dist / (tileLen * 55.0));
        if (fade <= 0.0) continue;
        float4 d = fftDispTex.Sample(sampW, float3(uv, (float)c));
        float4 n4 = fftNormTex.Sample(sampW, float3(uv, (float)c));
        s.h += d.y * sc.z * fade;
        s.grad += n4.xy * sc.w * fade;
        s.foam += n4.w * fade;
    }
    // #10150 200m取景标定: 远场法线趋平/细节衰减的视觉距离随 kW=camH/4.5
    // 等比放大 (camH=45m 取景下"远场"=10×远); tileLen·55 物理平铺域不变
    float kW = camH / 4.5;
    float flat = lerp(0.015, 1.0, exp(-dist * 0.0175 / kW));
    float hGain = (hGainBase > 0.0) ? waveHeight / hGainBase : 1.0;
    float cGain = (cGainBase > 0.0)
        ? lerp(0.4, 2.4, saturate(choppy)) * 0.669 : 1.0;
    s.grad *= flat * slopeGain * hGain * cGain;
    return s;
}

// 纯高度采样 (#2100 性能: 岸沫 shoaling 差分只需 .h)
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
// 云影 (#2100): 与 ps_clouds.hlsl cloudShape 同式复刻 (跨文件同步!) — 云层
// 密度场逐点对齐可见云。noiseScale=1/900 与 dx11_sky 云CB同值, 硬编码。
// ----------------------------------------------------------------------------
float oceanCloudDensity(float3 p) {
    float hf = saturate((p.y - cloudBase) / max(cloudThick, 1.0));
    float hp = smoothstep(0.02, 0.20, hf) * smoothstep(0.62, 0.48, hf);
    if (hp <= 0.0) return 0.0;
    float3 q = p - float3(windVX, 0.0, windVZ) * time;
    q *= 1.0 / 12500.0;
    float shape = skFbm3(q * 4.0, 3, 2.0, 0.5);
    float base = skRemap(shape, 0.30, 0.75, 0.82, 0.95);
    float2 wq = (p.xz - float2(windVX, windVZ) * time) / 12500.0;
    float2 morph = float2(skFbm2(wq * 1.146 + time * 0.05 * cloudEvolve + 5.2, 2, 2.5, 0.55),
                          skFbm2(wq * 1.146 - time * 0.04 * cloudEvolve + 9.7, 2, 2.5, 0.55)) - 0.44;
    float wb = saturate((skFbm2((wq + morph * 1.66) * 2.50 + 77.7, 2, 2.5, 0.55) - 0.19) * 2.8);
    wb = lerp(wb, 1.0, saturate(cloudCover) * saturate(cloudCover));
    float wc = saturate(cloudCover) * wb;
    float d = skRemap(base * hp, 1.0 - wc, 1.0, 0.0, 1.0) * wc;
    if (d <= 0.004) return 0.0;
    d = saturate(d);
    d = pow(d, lerp(1.30, 0.55, hf));
    d = d * d * (3.0 - 2.0 * d);
    return d * cloudDens;
}

// 云影透过率: 水面物理点沿光路径单采样 Beer; Ly 下限 0.15 封顶斜程。
float lightCloudShadow(float2 xz, float3 L) {
    if (L.y <= 0.02) return 1.0;
    float Ly = max(L.y, 0.15);
    float3 p0 = float3(xz.x, 0.0, xz.y);
    float d = oceanCloudDensity(p0 + L * ((cloudBase + cloudThick * 0.35) / Ly));
    float occ = exp(-d * 6.3 / Ly);
    return lerp(1.0, occ, saturate(Ly * 2.5));
}

// 交互波梯度 (鼠标/雨/声浪 → 高度场), 返回 (gradXY, height)
float3 interactionRipple(float2 iuv) {
    if (rippleOn < 0.5 || rippleStr <= 0.001) return 0.0;
    float asp = aspect;
    float2 hf = imageToHf(iuv, asp);
    float2 tc = saturate(hf);
    float dt_ = 2.0 / max(rippleRes, 8.0);
    float hP = rippleTex.Sample(samp, saturate(tc + float2(dt_, 0))).r
             - rippleTex.Sample(samp, saturate(tc - float2(dt_, 0))).r;
    float hQ = rippleTex.Sample(samp, saturate(tc + float2(0, dt_))).r
             - rippleTex.Sample(samp, saturate(tc - float2(0, dt_))).r;
    float h0 = rippleTex.Sample(samp, tc).r;
    float2 g = float2(hP, hQ) / (2.0 * dt_);
    g = clamp(g, float2(-1.5, -1.5), float2(1.5, 1.5));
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

// ----------------------------------------------------------------------------
// BSDF 核心 (#2180): 两入口共用整链 (波场法线→云影→SSR→折射/粒子→SSS→
// Fresnel→GGX→泡沫→合成→大气透视→tonemap/dither→边缘融合+障碍)。
//   iuv=图片UV, scrUV=屏幕UV(scene/hist采样), px=屏幕像素(dither),
//   xzW=波场采样域(含camH补偿), t=相机距离m, rd=视线单位向量,
//   m=mask值, sceneAlpha=原图alpha; 全屏入口 (gridMode=0) 返回最终混合色;
//   网格入口 (gridMode=1): FFT增益物理直出, alpha=blend (CPU alpha blend)。
// ----------------------------------------------------------------------------
float4 OceanBSDFCore(float2 iuv, float2 scrUV, float2 px, float2 xzW,
                     float2 xzPhys, float t, float3 rd, float m,
                     float sceneAlpha, int gridMode) {
    // 采样域增益: 全屏=视觉增益(无几何位移, 假坡度×5 补观感); 网格=真顶点
    // 位移已承担大尺度起伏, 法线增益取 2.4 让光照响应与位移几何匹配
    // (#10150 目检实测: 1.0 时波峰剪影线 std 仅 2.5px 波浪观感缺失)
    float slopeGain = gridMode ? 2.4 : 5.0;        // 全屏 kFftSlopeGain=5
    float hGainBase = gridMode ? 0.0 : 1.54;       // 0=禁用(物理直出)
    float cGainBase = gridMode ? 0.0 : 1.54;       // >0: choppy视觉增益带启用

    // ── 波场法线 ── (#2100: FFT 级联波场优先, Gerstner 计算失败回退)
    float wsH = 0.0;          // 波高 (SSS 用)
    float2 waveGrad = 0.0;    // 波梯度 (泡沫纹理扭曲用)
    float jacProxy = 1.0;     // Jacobian 代理 (Gerstner 回退路径 crest 用)
    float fftFoam = 0.0;      // FFT 泡沫场 (演化累计)
    float3 n = 0.0;
    if (r18.x > 0.5) {
        FftSum fs = fftWavesG(xzW, t, slopeGain, hGainBase, cGainBase);
        wsH = fs.h;
        waveGrad = fs.grad;
        fftFoam = fs.foam;
        n = normalize(float3(-fs.grad.x, 1.0, -fs.grad.y));
    } else {
        WaveSum ws = gerstnerWaves(xzW, t);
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

    // ── 云影 (#2100) ── (采样域=物理水面点 xzPhys, 由入口传入)
    float cloudOcc = lerp(1.0, 0.10, pow(saturate(cloudCover), 0.7));
    if (cloudShadow > 0.001 && cloudCover > 0.003) {
        float sunUpSh = smoothstep(-0.14, 0.04, sunDir.y);
        float3 Lsh = (sunUpSh > 0.5) ? sunDir : moonDir;
        cloudOcc = lerp(cloudOcc, lightCloudShadow(xzPhys, Lsh), saturate(cloudShadow));
    }

    float3 V = -rd;
    float cosV = max(dot(-V, n), 0.0);

    // 波场法线距离LOD: 远海波幅渐平, 近处全幅 (立体感/GGX耀斑载体)
    // #10150: 远场视觉距离 ×kW (200m取景标定, camH=45 时远场域 10×)
    float kW0 = camH / 4.5;
    float distFade = 1.0 - exp(-t * 0.0009 / kW0);
    float crestFade = saturate(1.0 - distFade);
    crestFade *= crestFade;
    // 网格入口顶点已含真实起伏, 法线不再压平 (物理直出): gridMode 强制1
    crestFade = gridMode ? 1.0 : crestFade;
    n = normalize(float3(n.x * crestFade, 1.0, n.z * crestFade));

    // ── 天空环境 (反射回退/环境光/雾色) ──
    float3 hazeCol = skHorizonColor(sunDir, turbidity, moonI, moonColor) * 1.35;

    // ── SSR 平面镜像反射 (#9656三轮: 水线支点镜像+全FB不均匀拉伸) ──
    float3 rrMir = float3(rd.x, -rd.y, rd.z);
    float3 skyRef = skSkyRadiance(rrMir, sunDir, turbidity, moonI, moonColor) * 1.30;
    float yLo = 0.0, yHi = iuv.y;
    [unroll] for (int k = 0; k < 8; k++) {
        float ym = 0.5 * (yLo + yHi);
        if (maskTex.Sample(sampMask, float2(iuv.x, ym)).r > 0.5) yHi = ym;
        else yLo = ym;
    }
    float waterY = yHi;
    float dpt = max(iuv.y - waterY, 0.0);
    float dBelow = saturate(dpt * 2.5);
    float2 wob = float2(n.x, n.z) * (0.55 * dBelow + 0.045);
    float2 wobUV = float2(wob.x * 0.35, wob.y - wob.y * 0.55 * dBelow);
    float top = max(waterY, 1e-3);
    float dMax = max(1.0 - waterY, 1e-3);
    float u = saturate(dpt / dMax);
    const float betaE = 0.60;
    float satH = saturate((camH - 0.5) / 11.5);
    float C = min(top, dMax * lerp(0.30, 8.0, satH));
    float phi = C * pow(u, betaE);
    float2 suv = float2(iuv.x + wobUV.x, waterY - phi + wobUV.y);
    suv = saturate(suv);
    float edge = smoothstep(0.0, 0.02, suv.x) * smoothstep(1.0, 0.98, suv.x)
               * smoothstep(0.0, 0.03, suv.y);
    float wHist = (histOn > 0.5)
        ? (1.0 - smoothstep(0.35, 0.65, maskTex.Sample(sampMask, suv).r)) : 0.0;
    float3 hitCol = lerp(pow(sceneTex.Sample(samp, imageUVToScreenUV(suv)).rgb, 2.2),
                         pow(histTex.Sample(samp, imageUVToScreenUV(suv)).rgb, 2.2),
                         wHist);
    float3 reflCol = lerp(skyRef, hitCol, edge);
    reflCol = lerp(reflCol, skyRef, distFade * 0.35);
    float3 waterTint = lerp(shallowCol, deepCol, 0.6) * 2.2;
    reflCol *= lerp(float3(1, 1, 1), saturate(waterTint), 0.68) * 0.86;

    // ── 折射: 采原图 + 水深吸收 (近岸清/远深蓝) ──
    // #10150 风主令: 岸坡物理 — 岸距搜索步固定(与带宽解耦), 破碎带包络
    // shoreEnv = 1−D_m/(波高/坡度): 泡沫带宽=波高/slope 自动 (缓坡宽带/
    // 陡坡窄带); D_m = shoreDist×200m 图宽标定。旧 shoreFoamWidth 手动
    // 带宽参数已删。
    float shoreEnv = 0.0;
    float shoreDist = 1e3;
    float shoreMCache = 1e4;   // 岸距 m (泡沫段浅水物理消费)
    {
        float sfs = 0.02;   // 搜索步基准 (UV, ≈4m)
        // #10150 风主反馈修复: 泡沫内侧多层硬边界 — 根因=搜索窗口三层离散
        // 截断 (4级上限8m跳0 / nearShore检测窗8m / dBreak边)。改: 粗检测
        // (4@60m) 命中才细搜; 7级对数 lv 0.25~16×sfs 覆盖 1~64m; 窗口顶
        // 端渐隐 — shoreEnv 全程连续。
        float winMax = sfs * 16.0;                 // 最远级 ≈64m
        bool nearShore = (m < 0.5);
        if (!nearShore) {
            float2 gd[4] = { float2(0, 1), float2(0, -1), float2(1, 0), float2(-1, 0) };
            [unroll] for (int g = 0; g < 4; g++) {
                float2 uv2 = iuv + gd[g] * (sfs * 15.0);   // 粗检测 ≈60m
                float mt2 = maskTex.Sample(sampMask, uv2).r;
                float vt2 = obstOn > 0.5 ? saturate(obstTex.Sample(sampMask, uv2).r) : 0.0;
                if (mt2 * (1.0 - vt2) < 0.5) nearShore = true;
            }
        }
        if (nearShore) {
            float2 dirs[4] = { float2(0, 1), float2(0, -1), float2(1, 0), float2(-1, 0) };
            float lv[7] = { 0.25, 0.5, 1.0, 2.0, 4.0, 8.0, 16.0 };
            [unroll] for (int q = 0; q < 4; q++) {
                float prevM = m, prevD = 0.0;
                [unroll] for (int k = 0; k < 7; k++) {
                    float d = sfs * lv[k];
                    float mt = maskTex.Sample(sampMask, iuv + dirs[q] * d).r;
                    float vt = obstOn > 0.5
                        ? saturate(obstTex.Sample(sampMask, iuv + dirs[q] * d).r) : 0.0;
                    float vm = mt * (1.0 - vt);
                    if (prevM >= 0.5 && vm < 0.5) {
                        float f = saturate((prevM - 0.5) / max(prevM - vm, 1e-3));
                        shoreDist = min(shoreDist, prevD + (d - prevD) * f);
                        break;
                    }
                    prevM = vm; prevD = d;
                }
            }
            // 破碎带包络 (米域): 带宽=波高/坡度 × 窗口渐隐 (64m 顶端连续收敛)
            float dBreak = max(waveHeight / max(shoreSlope, 0.02), 0.5);
            float shoreM = shoreDist * 200.0;
            shoreMCache = shoreM;
            float winFade = saturate((winMax * 200.0 - shoreM) / (winMax * 200.0 * 0.35));
            shoreEnv = (m < 0.5)
                ? 1.0
                : saturate(1.0 - shoreM / dBreak) * winFade;
        }
    }
    float depthN = saturate((1.0 - exp(-t * 0.0012)) * (1.0 - shoreEnv * 0.8) + deepMixBias);
    depthN = max(depthN, (1.0 - clarity) * 0.75);
    float depthAbs = depthN * (1.0 - clarity * 0.95);
    float2 refrOff = n.xz * (0.028 * refrStr) * (1.0 - distFade)
                   * (0.6 + 0.9 * (1.0 - clarity));
    float2 refrUV = saturate(iuv + refrOff);
    {
        float mRefr = maskTex.Sample(sampMask, refrUV).r;
        if (obstOn > 0.5)
            mRefr *= 1.0 - saturate(obstTex.Sample(sampMask, refrUV).r);
        float keep = smoothstep(0.25, 0.60, mRefr);
        float2 dR = refrUV - iuv;
        if (keep < 0.999 && dot(dR, dR) > 1e-9) {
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
                float2 dT = dR - nShore * dN;
                refrUV = saturate(iuv + dT + nShore * dN * keep);
            } else {
                refrUV = saturate(iuv + dR * max(keep, 0.30));
            }
        }
    }
    float4 scene = sceneTex.Sample(samp, scrUV);   // 边缘混合底图 (网格入口同)
    float3 bottom = pow(sceneTex.Sample(samp, imageUVToScreenUV(refrUV)).rgb, 2.2);
    float4 pov = 0.0;
    float pa = 0.0;
    {
        float2 sp = imageUVToScreenUV(refrUV) * screenSize;
        float2 puv = (sp - partOrig) / max(partSize, float2(1.0, 1.0));
        if (partFlip > 0.5) puv.y = 1.0 - puv.y;
        pov = partTex.Sample(samp, saturate(puv));
        pa = smoothstep(0.18, 0.45, pov.a);
        bottom = lerp(bottom, pow(pov.rgb, 2.2), pa);
    }
    float3 absorb = lerp(shallowCol, deepCol, depthN);
    absorb = lerp(absorb, absorb * absorb * 2.4, (1.0 - clarity) * 0.65);
    float3 scatter = absorb * (0.35 + 0.65 * lerp(1.0, dayF, 0.8));
    scatter *= 0.38 + 0.62 * clarity;
    scatter *= 0.85;
    float3 refrCol = lerp(scatter, bottom * lerp(1.0, absorb * 2.6, 0.42),
                          saturate(1.0 - depthAbs) * clarity);
    refrCol *= lerp(1.0, lerp(1.0, cloudOcc, 0.55), saturate(cloudShadow))
             * lerp(1.0, saturate(depthAbs) * 0.75 + 0.25, saturate(cloudShadow));

    // ── Atlas SSS 透光 ──
    {
        float occlS = cloudOcc;
        float sssH = 0.60 * max(0.0, wsH + waveHeight * 0.35)
                   * pow(max(dot(sunDir, -V), 0.0), 4.0)
                   * pow(0.5 - 0.5 * dot(sunDir, n), 3.0);
        float sssNear = 0.5 * cosV * cosV;
        refrCol += lerp(shallowCol, shallowCol * float3(0.90, 1.15, 0.85), 0.60)
                 * (sssH + sssNear * 0.30) * sunColor * occlS * clarity
                 * smoothstep(-0.04, 0.03, sunDir.y) * 0.90;
    }

    // ── Fresnel ──
    float F = 0.05 + 0.45 * pow(1.0 - cosV, 5.0);
    F = saturate(F * reflStr * 0.95);

    // ── GGX 太阳/月亮耀斑 ──
    float occl = cloudOcc;
    float3 nSpec = normalize(float3(n.x - rip.x * 0.35, 1.0,
                                    n.z - rip.y * 0.35));
    float rough = lerp(0.15, 0.33, 1.0 - distFade);
    float3 spec = sunColor * ggxSpec(nSpec, V, sunDir, rough) * sunGlitter * 0.3
                * smoothstep(-0.04, 0.03, sunDir.y) * occl;
    spec += moonColor * moonI * ggxSpec(nSpec, V, moonDir, rough + 0.05)
          * sunGlitter * 0.22 * occl;
    spec = min(spec, float3(5.5, 5.5, 5.5));

    // ── 泡沫 (worley Gerstner回退 / FFT Jacobian 场 + fbm碎粒) ──
    float wMix = 0.0; float patchW = 0.0;
    if (r18.x <= 0.5) {
        float2 fuv = xzW * 0.55 + rip.xy * 0.05 + waveGrad * 1.15;
        fuv -= windXZ * time * 0.025;
        float wR = worleyTex.SampleLevel(sampW, fuv, 0).r;
        float wG = worleyTex.SampleLevel(sampW, fuv * 2.31 + float2(0.37, 0.71), 0).g;
        float wA = worleyTex.SampleLevel(sampW, fuv * 0.77 + float2(0.11, 0.53), 0).a;
        float tt = abs(frac(time * 0.05) * 2.0 - 1.0);
        wMix = lerp(wR * 0.55 + wG * 0.45,
                    wA * 0.55 + wG * 0.45, tt * 0.5);
        float patch = smoothstep(0.60, 0.80, wMix);
        float patchFine = smoothstep(0.66, 0.84, wG);
        float feather = smoothstep(0.35, 0.60,
                                   worleyTex.SampleLevel(sampW, xzW * 0.22, 0).r);
        patchW = (0.60 * patch + 0.40 * patchFine) * lerp(0.55, 1.0, feather);
    }
    float2 fuvF = xzW * 1.1 + rip.xy * 0.06 - windXZ * time * 0.02;
    float fineTex = skFbm2(fuvF, 2, 2.5, 0.55);
    float midTex = skFbm2(fuvF * 0.22 + 3.7, 2, 2.5, 0.55);
    float fineC = saturate((fineTex - 0.44) * 2.8 + 0.5);
    float midC = saturate((midTex - 0.44) * 2.8 + 0.5);
    float foamGrain = lerp(0.38, 1.0, fineC) * lerp(0.55, 1.0, midC);

    float crest = (r18.x > 0.5)
        ? smoothstep(0.0, 1.0, fftFoam * 0.75) * exp(-t * 0.0075 / kW0)
          * foamGrain
        : smoothstep(0.46, 0.24, jacProxy) * patchW * 0.85
          * saturate(1.0 - distFade * 0.6);
    crest *= lerp(0.40, 1.0, dayF);
    crest *= 0.1;

    float along = xzW.x * 0.55 + xzW.y * 0.85;
    float surgePh = time * 1.6 - shoreEnv * 6.0
                  + sin(along * 0.60 + time * 0.11) * 2.2;
    float pulse = pow(saturate(surgePh * 0.5 + 0.5), 2.0);
    float shoreFoam; float rainFoam;
    if (r18.x > 0.5) {
        // #10150 风主令: FFT 海洋岸边泡沫=浅水破碎物理 (非硬编码):
        //   水深 d=岸距×slope → Green 浅水变形放大 → 破碎极限 0.78d
        //   (Miche 准则) 钳制 → 超限能量转白沫 (连续等值线边界)。
        //   泡沫出现位置/带宽/强度全由 波高×坡度×FFT局部波高 物理决定。
        float jFoam = saturate(fftFoam * 0.9 + max(-rip.z, 0.0) * 1.6);
        float depth = max(shoreM_cache * shoreSlope, 0.01);   // 水深 m
        float dRef = max(waveHeight / max(shoreSlope, 0.02), 0.5);  // 破碎带沿宽
        float greenK = 1.0 + 0.8 * (1.0 - saturate(depth / dRef));  // 浅水变形
        float hCap = 0.78 * depth;                            // Miche破碎极限
        float hWant = abs(wsH) * greenK * 2.0;                // 深水波高(FFT有效波高~2σ)
        float foamE = saturate(hWant / max(hCap, 1e-3) - 0.85); // 破碎能量余量
        float foamTex = saturate(smoothstep(0.0, 1.0, jFoam * 0.75 + foamE)
                                 * foamGrain);
        float2 e = float2(2.2, 0.0);
        float hX = fftHeight(xzW + e, t);
        float hY = fftHeight(xzW + e.yx, t);
        float shoal = 1.0 + shoreEnv * 1.6;
        float steep = length(float2(hX - wsH, hY - wsH)) / e.x * shoal;
        float breakF = smoothstep(0.25, 0.60, steep);
        surgePh += (fineTex - 0.5) * 3.5;
        float waveGrp = pow(saturate(0.5 + 0.5 * sin(surgePh)), 1.5);
        float pulseK = lerp(0.45, 1.0, waveGrp);
        shoreFoam = saturate(foamE + breakF * 0.6) * pulseK * foamTex
                  * exp(-t * 0.0075 / kW0);
        rainFoam = smoothstep(0.28, 0.52, -rip.z) * saturate(fftFoam * 1.3)
                 * foamGrain * 0.7;
    } else {
        float2 fuvG = xzW * 0.55 + rip.xy * 0.05 + waveGrad * 1.15
                    - windXZ * time * 0.025;
        float fineW = worleyTex.SampleLevel(sampW, fuvG * 2.31 + float2(0.37, 0.71), 0).g;
        float foamTex = saturate((wMix * 0.55 + fineW * 0.45 - 0.28) * 2.6);
        float rag = worleyTex.SampleLevel(sampW, float2(along * 0.30, shoreEnv * 2.5), 0).b;
        float band = shoreEnv * (0.60 + 0.40 * rag);
        shoreFoam = band * (0.45 + 0.55 * pulse)
                * (0.30 + 0.70 * foamTex) * 0.5;
        rainFoam = smoothstep(0.16, 0.45, -rip.z) * patchW;
    }
    float2 dxw = ddx(xzW), dyw = ddy(xzW);
    float wpp = max(length(dxw), length(dyw));
    wpp = max(wpp, 1e-4);
    float2 buv2 = (xzW - windXZ * time * 0.03 + rip.xy * 0.15) / (3.0 * wpp);
    float n1 = skFbm2(buv2, 2, 2.2, 0.55);
    float n2 = skFbm2(buv2 * 2.7 + 4.4, 2, 2.2, 0.55);
    float grains = n1 * 0.65 + n2 * 0.35;
    float foam = saturate(crest + shoreFoam * foamAmt + rainFoam)
               * lerp(0.42, 1.0, saturate((grains - 0.34) * 2.8));
    foam *= crestFade;

    // ── 合成 (线性) ──
    float3 col = lerp(refrCol, reflCol, F);
    col *= 1.0 - 0.45 * (1.0 - clarity) * (1.0 - clarity);
    {
        float grazing = pa * saturate(F - 0.12) * 0.42 * (1.0 - distFade * 0.7);
        col = lerp(col, pow(pov.rgb, 2.2), grazing);
    }
    col += spec;
    col += hazeCol * flashI * 0.5 + reflCol * flashI * F * 0.65;
    float foamStormF = smoothstep(0.55, 1.0, cloudCover);
    float foamLitK = lerp(1.0, 0.14 + 0.06 * moonI, 1.0 - dayF)
                   * lerp(1.0, 0.52, foamStormF);
    float3 foamCol = lerp(hazeCol, float3(0.73, 0.67, 0.62), 0.60) * foamLitK;
    col = lerp(col, foamCol, saturate(foam));

    // ── 大气透视 (远海混入地平线雾) ──
    float aero = 1.0 - exp(-t * 0.00012 * (1.0 + fogDensity * 5.0));
    col = lerp(col, hazeCol, saturate(aero));

    // ── 色调映射 → 显示空间 ──
    float3 oceanDisp = skTonemap(max(col, 0.0), exposure);
    oceanDisp += skDither(px) / 255.0;

    // ── 边缘融合 (mask 覆盖度→海洋/底图权重; #10112八轮 全GPU mip模糊) ──
    float ef = saturate(edgeFade);
    float blurR = lerp(1.5 / 1024.0, 0.08, ef);
    float mBlur = skMaskBlur(maskTex, sampMask, iuv, blurR);
    float bandLo = lerp(0.30, 0.0, ef);
    float bandHi = lerp(0.70, 0.88, ef);
    float blend = smoothstep(bandLo, bandHi, mBlur);
    if (obstOn > 0.5) {
        float ob = saturate(obstTex.Sample(sampMask, iuv).r);
        blend *= (1.0 - ob);
    }
    // 混合带动态化 (#风主十五轮): 底图分量 fbm ±18% 流动调制
    float wobC = skFbm2(xzW * 1.4 + windXZ * time * 1.8, 2, 2.4, 0.55) - 0.5;
    float3 sceneDyn = scene.rgb * (1.0 + wobC * 0.18 * (0.30 + 0.70 * dayF));
    float3 finalCol = lerp(sceneDyn, oceanDisp, blend);
    // 网格入口: RGB=纯海洋, alpha=blend → CPU alpha blend 与上式等价;
    // A 通道保持底图 alpha (DComp 窗口透明语义, blend state A:ZERO/ONE)。
    // 远场淡出: t→gridRadius(r22.w) 时 blend→0 (250m 起过渡), 消掠射角
    // 下远场三角形的竖条/拉丝伪影 — 250-300m 带全屏早退底图无缝接管
    if (gridMode) {
        float gFade = saturate((r22.w - t) / 50.0);
        return float4(oceanDisp, blend * gFade);
    }
    return float4(finalCol, sceneAlpha);
}
