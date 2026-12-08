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
#include "hlsl/common/deform_warp.hlsl"   // #2191 布料变形场 UV 校正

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
    float4 r21;  // x=oceanHorizon 水面线框bbox顶边=海洋几何地平线 (#10112);
                 // y=#2564 hdrOut(1=主RT线性光); z=#2663 云轨迹交互开关(与天空云同步)
    float4 r22;  // #2180 网格pass: xy=clipmap原点世界xz, z=gridOn(本入口恒1), w=保留
    float4 r23;  // #2191 x=deformOn(布料变形场有效), y=deformDiv(网格分度);
                 // zw=#2218 水流平流累计偏移(世界xz m, CPU积分 — 拖流速滑条连续)
    float4 r24;  // #2209: xy=流速向量(m/s 世界xz); zw=#10288 涟漪HF累计平流
                 // 偏移(HF UV — 消费端 -offset 采样/注入端 +offset 回写=零扩散)
    float4 r25;  // #2218 v5: x=级联0水平位移增益, y=级联1 (choppy滑条物理场)
    float4 r26;  // #3028 x=太阳视直径(度 sunDiskSize), y=月亮视直径(度 moonDiskSize),
                 // zw=保留 — 耀斑瓣宽与天体盘角尺寸卷积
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
#define morphPhase   r20.w   // #2908 morphEff 插值相位 (与天空 crossfade 同节奏
                             // 连续推进; dx11_ocean 填 csp.morphEff, 3D噪声z轴坐标)
#define oceanHorizon r21.x
#define hdrOut       r21.y    // #2564: 1=主RT线性光 (输出线性·exposure, scene采样免解码)
#define cloudBrushOn r21.z    // #2663 云轨迹交互 (云影与天空云同步调制)
#define cloudBrushK  r21.w    // (#2851 起未用: 竖向窗改族别公式 skTrailRod) — CB 槽保留布局
#define camXZ        r22.xy   // #2180 网格原点=虚拟眼正下方世界xz (全屏入口=0,0)
#define deformOn     r23.x    // #2191 布料变形场有效
#define deformDiv    r23.y    // #2191 deform 网格分度
#define flowXZ       r24.xy   // #2209 水流速度向量 m/s 世界xz (含方向)
// #2218 水流平流偏移 = r23.zw (CPU 每帧积分 u·dt, 仿涟漪 r24.zw 模式):
// 旧式 flowXZ·time 乘法在拖流速滑条时 u 突变 → 偏移瞬跳 Δu·t 整场瞬移;
// 积分式换速只改变后续增量, 波面连续。输运速度=flowSpeed 纯值
// (水体质量输运与波动画钟解耦: waveSpeed 只缩放谱相速传播, 不缩放输运,
// 与涟漪HF平流/浮叶漂移三方同速一致)。
#define flowOff      (r23.zw)
#define sunDiskDeg   r26.x   // #3028 太阳视直径 (度; 面板/滚轮缩放, 默认1.35)
#define moonDiskDeg  r26.y   // #3028 月亮视直径 (度, 默认1.24)

// #2564: 主RT场景采样解码 — LDR: 存储值=显示域 → pow2.2 (现行为原样);
// HDR: 已线性光 → 原样直出 (粒子纹理 pov 仍为 8bit 显示域, 解码保留)
float3 skSceneDecode(float3 c) {
    return (hdrOut > 0.5) ? max(c, 0.0) : pow(max(c, 0.0), 2.2);
}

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
Texture2D<float> shoreDistTex : register(t10);  // #10150 岸距离场 R32F (米,
                                                // 水>0岸<0; CPU EDT 连续场)
    StructuredBuffer<float4> deformBuf : register(t11);  // #2191 布料变形场 (主图 VS 同款;
                                                      // deformOn=0 时保证不访问, null 安全)
    Texture2D cloudTrailTex : register(t13);  // #2663 云层轨迹交互场 (dx11_sky 同一张;
                                              // cloudBrushOn=0 时保证不访问, null 安全)
                                              // (#2851: t14 笔迹半径记录场已删)
    // #2795 水线 LUT (W×1 R32F, ps_waterline_lut 每帧预计算): SSR 段原每像素
    // 8 次 mask 二分 → 1 次查表。null 时回退原逐像素二分 (健壮性)。
    Texture2D waterLutTex : register(t15);
    // #2795 云影 LUT (256² R16F, ps_cloud_shadow_lut 低频预计算, 域
    // [-r22.w, r22.w]²): 海面每像素 oceanCloudDensity (7×skFbm2+trail 采样)
    // → 1 次查表。null 时回退原实时路径。
    Texture2D cloudShadLutTex : register(t16);
    // #2795 天空辐射 LUT (257×129 RGBA16F, ps_sky_rad_lut 每帧预计算): 反射链
    // skSkyRadiance (解析单散射 ~300 ALU) + skHorizonColor → 1 次查表。
    // 末行=地平线色; A=1 有效, null/未建 (A=0) 回退原解析链。
    Texture2D skyRadLutTex : register(t17);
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
    float t = time * max(waveSpeed, 0.05);   // 波速地板: 0 仍缓慢动态 (与 FFT 端同口径)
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
    // 水流=整体平移 (r23.zw 积分偏移, 调用方已减 flowOff); c1 法线/泡沫
    // 沿流向三角模糊 (1,2,3,2,1)/9, 跨度 W=u/30s — 平移表观>30Hz 的频闪
    // 归零, 横向细节保留; u=0 时 W=0 单点=与原版一致。c0 谱端 2m 低通,
    // 显示安全单 tap。采样显式 LOD (像素足迹 vs texel): mip 链由 CPU 端
    // GenerateMips 生成, 兼作远场反走样。
    float uMag = length(flowXZ);
    float2 blurDir = (uMag > 0.001)
        ? flowXZ / uMag * (min(uMag / 30.0, 0.5) / 4.0) : 0.0;
    float pxW = dist * (2.0 * tan(fovV * 0.5)) / max(screenSize.y, 1.0);
    [unroll] for (int c = 0; c < 2; c++) {
        float4 sc = (c == 0) ? r16 : r17;
        float2 uv = xz * sc.xy;
        float tileLen = 1.0 / max(min(sc.x, sc.y), 1e-6);
        float fade = saturate(1.0 - dist / (tileLen * 55.0));
        if (fade <= 0.0) continue;
        float lod = max(0.0, log2(pxW / (tileLen / 512.0)));
        float h = 0.0, foam = 0.0, wsum = 0.0;
        float2 grad = 0.0;
        if (c == 0) {
            // (#2804) norm.z=波高(unpack装入) — 单tap取h+grad+foam, 省1次disp采样
            float4 n4 = fftNormTex.SampleLevel(sampW, float3(uv, 0.0), lod);
            s.h += n4.z * sc.z * fade;
            s.grad += n4.xy * sc.w * fade;
            s.foam += n4.w * fade;
            continue;
        }
        float2 dUV = blurDir * sc.xy;
        // #2795: 水流静止 (blurDir=0) 时 5 邻域全为同一点 — 单 tap 数学等价
        // (加权平均÷wsum=原值), 省每像素 8 次重复采样 (海面主体全覆盖)
        if (dot(dUV, dUV) < 1e-12) {
            // (#2804) norm.z=波高 — 单tap取h+grad+foam (同cascade0)
            float4 n4 = fftNormTex.SampleLevel(sampW, float3(uv, 1.0), lod);
            s.h += n4.z * sc.z * fade;
            s.grad += n4.xy * sc.w * fade;
            s.foam += n4.w * fade;
            continue;
        }
        [unroll] for (int k = -2; k <= 2; ++k) {
            float w = 3.0 - abs((float)k);
            float2 o = dUV * (float)k;
            float4 n4 = fftNormTex.SampleLevel(sampW, float3(uv + o, 1.0), lod);
            h += n4.z * w; grad += n4.xy * w; foam += n4.w * w;
            wsum += w;
        }
        s.h += h / wsum * sc.z * fade;
        s.grad += grad / wsum * sc.w * fade;
        s.foam += foam / wsum * fade;
    }
    // #10150 泡沫波高联动: Jacobian 白帽场是谱固有属性 (与 waveHeight 无关)
    // — 波高0时位移平坦但泡沫场仍非零 = "平静水面挂白沫"。
    // #2215 系数 2.2→4.0: 默认微浪 0.16m 下旧值压制泡沫至 35% (量级远低
    // 参考项目), 4.0 时默认 64%/0.25m 全量/波高0 仍归零 (语义不变)。
    s.foam *= saturate(waveHeight * 4.0);
    // #10150 200m取景标定: 远场法线趋平/细节衰减的视觉距离随 kW=camH/4.5
    // 等比放大 (camH=45m 取景下"远场"=10×远); tileLen·55 物理平铺域不变
    float kW = camH / 4.5;
    float flat = lerp(0.015, 1.0, exp(-dist * 0.0175 / kW));
    float hGain = (hGainBase > 0.0) ? waveHeight / hGainBase : 1.0;
    // #2201 choppy 分段映射 (与 vs_ocean_grid.hlsl cg 同式同步): 修旧
    // saturate 上半程 [1,2] 死区; ≤1 与旧值逐字节一致 (默认观感不变)
    float cGain = (cGainBase > 0.0)
        ? ((choppy < 1.0) ? lerp(0.4, 2.4, max(choppy, 0.0))
                          : lerp(2.4, 3.2, min(choppy, 2.0) - 1.0)) * 0.669
        : 1.0;
    s.grad *= flat * slopeGain * hGain * cGain;
    return s;
}

// ----------------------------------------------------------------------------
// 云影 (#2100): 与 ps_clouds.hlsl cloudShape 同式复刻 (跨文件同步!) — 云层
// 密度场逐点对齐可见云 (形态域); 覆盖面积语义 (#15864) 各域独立精确标定
// (天空 wb 分布与海面不同 → 分位表分域, 语义同为滑条=面积分数)。
// noiseScale=1/900 与 dx11_sky 云CB同值, 硬编码。
// ----------------------------------------------------------------------------
// (#15864) wb 上尾精确分位 — CPU 300万样本复现本域 wb 式 (morph warp +
// Perlin 3D) 的**经验面积反函数**分段表 (t 网格扫描 → area(t)=
// mean(smoothstep(t±0.02, wb)) 精确含 edge 效应; 高段陡区手工加密节点)。
// 旧 wbQuantileOcean 用天空 wb 分布的六阶多项式: 本域 wb=(x-0.19)·2.8 斜率
// 大 → 双饱和 (P(wb=0)=29%, P(wb=1)=4.2%) → ①多项式错配 cov=0.5 档面积
// 40% (真实门限 0.23 vs 多项式 0.35) ②cov=0 门限 0.96 → P=5.1% 晴空云影
// 地板 ③cov<4.2% 无表达 (平顶)。表端点: t(0)=1.06 越过平顶=硬零,
// t(1)=-0.08 敞开全值域=满铺。
static const float kQOcCov[18] = { 0.000, 0.020, 0.050, 0.100, 0.200, 0.300,
                                   0.400, 0.500, 0.600, 0.680, 0.720, 0.760,
                                   0.800, 0.840, 0.880, 0.920, 0.960, 1.000 };
static const float kQOcT[18]   = { 1.0600, 1.0000, 0.9660, 0.8180, 0.6240,
                                   0.4780, 0.3480, 0.2300, 0.1180, 0.0300,
                                   0.0120, 0.0080, 0.0040, 0.0000, -0.0040,
                                   -0.0080, -0.0120, -0.0800 };
float oceanTArea(float cov) {
    cov = saturate(cov);
    int i = 0;
    [unroll] for (int k = 0; k < 17; k++)
        if (cov >= kQOcCov[k + 1]) i = k + 1;
    float x0 = kQOcCov[i], x1 = kQOcCov[min(i + 1, 17)];
    float fr = saturate((cov - x0) / max(x1 - x0, 1e-6));
    return lerp(kQOcT[i], kQOcT[min(i + 1, 17)], fr);
}

float oceanCloudDensity(float3 p) {
    float hf = saturate((p.y - cloudBase) / max(cloudThick, 1.0));
    float hp = smoothstep(0.02, 0.20, hf) * smoothstep(0.62, 0.48, hf);
    // #2730 笔迹体积足迹 (与 ps_clouds 共用 skTrailTube 同一几何规则) —
    // 天然云型无占据处也能生成 (晴空云影), 故早退门限含 bandMask
    float bandMask = 0.0;
    float trHole = 0.0;
    // #2851: 与 ps_clouds 同一规则 — **方向域** skTrailRayC 单采样双通道 (R=立柱云影
    // 按族别竖向窗自云底起立, G=洞沿「相机↔鼠标云底部3D点」整条视线贯穿); 逐视线
    // 恒定 → 与步进无关 (风补偿留周期快照语义, 不做 live 直写)
    if (cloudBrushOn > 0.5 && p.y > 1.0) {
        float2 cRay = skTrailRayC(p);
        float2 tuv = (cRay + 40960.0) * (1.0 / 81920.0);
        float2 ef = smoothstep(0.0, 0.03, tuv)
                  * (1.0 - smoothstep(0.97, 1.0, tuv));
        float4 tr = cloudTrailTex.SampleLevel(samp, tuv, 0) * (ef.x * ef.y);
        bandMask = skTrailBrush(tr.r)
                 * skTrailRod(hf, skTrailDev(cloudBase, cloudThick), cloudThick);
        bandMask *= 1.0 - tr.g * saturate(tr.b - tr.a);   // 空洞只削更旧材质 (#13326)
        trHole = tr.g;
    }
    if (hp <= 0.0 && bandMask <= 0.0) return 0.0;
    float3 q = p - float3(windVX, 0.0, windVZ) * time;
    q *= 1.0 / 12500.0;
    float shape = skFbm3(q * 4.0, 3, 2.0, 0.5);
    float base = skRemap(shape, 0.30, 0.75, 0.82, 0.95);
    float2 wq = (p.xz - float2(windVX, windVZ) * time) / 12500.0;
    // #2908 方案A (同步 ps_clouds weatherAt 根修): morph = 3D 噪声 z 轴连续
    // 推进 — 旧 morphA/morphB 双固定场按 morphPhase 的 cos 包络交叉淡化 =
    // 两形态 6.7s 往返摆动 (与天空云同病灶; 影随云动时不同步的「节奏反复」
    // 组成部分)。morphPhase 现为 dx11_ocean 填入的 morphEff 插值相位 (与天空
    // crossfade 同节奏连续推进, 见 cloudShowParams); z=morphPhase·2.2 与天空
    // kMorphZ 同标度 (呼吸感联动: Δz≈k·0.15·e·周期 自归一)。wq·1.146 标度 /
    // warp 幅度 1.66 / wb 域 (·2.50+77.7) 与 x/y 偏移去相关 (5.2/9.7) 逐项
    // 保持; 用 skFbm3P (真 Perlin C², skFbm3 的标量 normalize=sign() 退化
    // 对角平面波 = 斑驳源)。
    float2 morph = float2(skFbm3P(float3(wq * 1.146 + 5.2, morphPhase * 2.2),
                                  2, 2.5, 0.55),
                          skFbm3P(float3(wq * 1.146 + 9.7, morphPhase * 2.2),
                                  2, 2.5, 0.55)) - 0.44;
    float wb = saturate((skFbm2((wq + morph * 1.66) * 2.50 + 77.7, 2, 2.5, 0.55) - 0.19) * 2.8);
    // (#15864 风主令) 云覆盖率 = **面积语义** (与 ps_clouds covAreaMask 同步): 滑条
    // 决定「哪些区域有云」(wb 分位门限面积掩码), 浓度场不再被滑条抬平/相乘 —
    // 旧式 wb=lerp(wb,1,cov²) + wc=cov·wb 是遮蔽度语义的饱和曲线 (天空已改面积
    // 语义, 海面链不同步 = 云影/耀斑随滑条行为与天空不一致 = 光照混乱源)。
    // 分位表 oceanTArea 按本域 wb 分布独立 CPU 标定 (见上方注释)。形态门限/幅度
    // 保留 wb 起伏 (絮缘), 滑条只进面积。
    float tArea = oceanTArea(saturate(cloudCover));
    float areaM = smoothstep(tArea - 0.02, tArea + 0.02, wb);
    float wc = saturate(wb * 0.9);   // 形态门限+幅度: wb 起伏 (μ0.34), 与滑条解耦
    // #2663/#2730 笔迹足迹注入 (与 ps_clouds 同式): 管内等效覆盖率抬到满,
    // 占据度剖面 bandMask 替代该处云型高度梯度 hp → 天然云影链塑形;
    // 空洞 trHole 只削天然云, 笔迹已在上方按年龄序自保护。
    // (#15864) 面积门限乘入浓度: 天然云只在滑条选出的团簇区有影; 笔迹区
    // bandMask 顶替 (恒有材质, 与 ps_clouds 同语义)。
    wc = max(wc * areaM * (1.0 - trHole), bandMask);
    float d = skRemap(base * max(hp, bandMask), 1.0 - wc, 1.0, 0.0, 1.0) * wc;
    if (d <= 0.004) return 0.0;
    d = saturate(d);
    // #2730: 笔迹云影用自身剖面高度 (0.5), 不吃天然层 hf → 阴影不随云厚漂移
    d = pow(d, lerp(1.30, 0.55, bandMask > 0.001 ? 0.5 : hf));
    d = d * d * (3.0 - 2.0 * d);
    // #2730 (风主令): 笔迹云影密度 = 普通云密度的 1/3; (#2870 风主令#14442:
    // 再减半 → 1/6, 与 ps_clouds 生成链同步)
    return d * cloudDens * (bandMask > 0.0 ? (1.0 / 6.0) : 1.0);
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
// #10288 平流=采样域偏移: HF内容不动, 采样坐标 -r24.zw (CPU注入端同源
// +offset 回写); WRAP采样=环流出边界回卷, 替代旧saturate钉边
float3 interactionRipple(float2 iuv) {
    if (rippleOn < 0.5 || rippleStr <= 0.001) return 0.0;
    float asp = aspect;
    float2 hf = imageToHf(iuv, asp) - r24.zw;
    float dt_ = 2.0 / max(rippleRes, 8.0);
    // #2795 前向差分 3 采样 (原中心差分 5 采样): 梯度求值点前移半 texel,
    // 一阶精度对 512+ 高度场的波纹坡度视觉不可分辨; 4K 水域每 px 省 2 采样
    float h0 = rippleTex.Sample(sampW, hf).r;
    float hP = rippleTex.Sample(sampW, hf + float2(dt_, 0)).r - h0;
    float hQ = rippleTex.Sample(sampW, hf + float2(0, dt_)).r - h0;
    float2 g = float2(hP, hQ) / dt_;
    // HF texel 空间物理各向同性 (imageToHf 把短轴按 aspect 压缩 → 两轴每 texel
    // 折合显示像素相等) → 各向同性等步长的中心差分梯度已是物理坡度, 直供世界
    // 法线, 不得再做单轴换算 (旧代码误套 ps_render 的 offset 反变换且方向相反:
    // 竖图÷asp/横图×asp → 单轴过放大 1/asp(竖)/asp(横), 方图无感; 弱内容即撞
    // clamp±1.5 = 非方图底部搅乱的方向性来源)。
    g = clamp(g, float2(-1.5, -1.5), float2(1.5, 1.5));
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

// #3028 有限角光源瓣宽展宽: 天体盘视半径 θ 与波面法线分布卷积 — 镜面反射中
// L 偏移 δ 使半程向量偏移 ≈δ/2, 故等效粗糙展宽 = tan(θ/2)/2 (与 rough 同域)。
// 默认日盘 1.35° → 0.0059 (对 rough≥0.15 无感, 零回归); 30° → 0.134 (斑面大幅
// 扩散、峰值随 GGX 归一化自动降低 = 能量守恒)。
float bodySpread(float diskDeg) {
    float rHalf = radians(max(diskDeg, 0.0)) * 0.5;         // 视半径
    return tan(min(rHalf, radians(30.0))) * 0.5;
}
// 气溶胶前向散射 aureole 附加展宽: τM_eff(0→0.645) → 0→tan4°≈0.07
// (浑浊度↑ → 耀斑扩散成柔光带而非锐利碎点)
float hazeSpread() {
    return tan(radians(4.0) * saturate(skTauAerosolEff(turbidity) / 0.645));
}

// 直射太阳可见度闸 (#3028 风主令#15358): 高浑浊或密云完全遮蔽太阳 → 耀斑归零。
// 气溶胶直射消光 exp(-τM·6·am) (τM=0.030·turb^1.3; turb0=纯瑞利 → 恒1 零回归) ×
// 云层遮蔽 (概率语义 #15864: 面积×密度 = 太阳方向被云遮概率 — cov1/dens1→0;
// 面积 0.5×dens0.8→cv0.37→vis≈0.7 = 半空云太阳七成可见, 缝隙仍全透)。
float sunBeamVis() {
    float am = min(skAirMass(max(sunDir.y, 0.02)), 6.5);
    float haze = exp(-skTauAerosol(turbidity) * 6.0 * am);
    float cv = saturate(cloudCover * (0.30 + 0.70 * cloudDens));
    return haze * saturate(1.0 - pow(cv, 1.5) * 1.4);
}

// 世界点 → 图片UV (虚拟相机逆投影: skImageUVToRay 的反向, SSR 用)
// #10150二轮: v 锚点= oceanHorizon (水面mask顶缘) 与射线构建一致 —
// 不受天气天际线限制 (天池/人工水面 mask 可位于天际线上方)。
float2 worldToImageUV(float3 P) {
    float3 d = normalize(P - float3(0.0, camH, 0.0));
    float fovH = 2.0 * atan(tan(fovV * 0.5) * max(aspect, 1e-4));
    float yaw = atan2(d.x, d.z);
    float pitch = asin(clamp(d.y, -1.0, 1.0));
    return float2(0.5 + yaw / max(fovH, 1e-4),
                  oceanHorizon - pitch / max(fovV, 1e-4));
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
    // #2209 水流平流: 波场采样域沿水流向量整体偏移 — FFT位移/法线/泡沫、
    // Gerstner、细节毛细波、worley/fbm 泡沫域全部随水流输运 (本函数内
    // xzW 的全部消费点均为水面固有属性, 均应平流; 常数偏移不动 ddx/ddy)。
    // 与 vs_ocean_grid 顶点位移采样域同源平移 = 几何波峰/法线/泡沫对齐。
    // 不平流: xzPhys (云影物理点)/iuv (mask/岸距场/折射/SSR 图片空间)。
    xzW -= flowOff;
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
    // (#15864) 面积语义: cloudOcc 基线 = 面积平均遮蔽 (cov 份被遮×0.10 + 缝隙全透) —
    // 旧 pow(cov,0.7) 是遮蔽度语义的过强衰减 (面积 0.5 → 0.45 vs 平均 0.55)。
    float cloudOcc = lerp(1.0, 0.10, saturate(cloudCover));
    if (cloudShadow > 0.001 && cloudCover > 0.003) {
        // #2795: 优先查低频预计算 LUT (域 [-r22.w,r22.w]², xzPhys t 钳域内);
        // null (0) 回退原实时 oceanCloudDensity 链
        float shLut = cloudShadLutTex.SampleLevel(sampMask, xzPhys / (2.0 * r22.w) + 0.5, 0).r;
        if (shLut > 0.0) {
            cloudOcc = lerp(cloudOcc, shLut, saturate(cloudShadow));
        } else {
            float sunUpSh = smoothstep(-0.14, 0.04, sunDir.y);
            float3 Lsh = (sunUpSh > 0.5) ? sunDir : moonDir;
            cloudOcc = lerp(cloudOcc, lightCloudShadow(xzPhys, Lsh),
                            saturate(cloudShadow));
        }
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
    // #2795: skHorizonColor 视线无关 (每帧常量) — 查 LUT 末行 (v=1 CLAMP),
    // A=0 (LUT 未建/失败) 回退原解析调用
    float4 radLutH = skyRadLutTex.SampleLevel(samp, float2(0.5, 1.0), 0);
    float lutOk = radLutH.a > 0.5 ? 1.0 : 0.0;
    float3 hazeCol = lutOk > 0.5 ? radLutH.rgb * 1.35
                  : skHorizonColor(sunDir, turbidity, moonI, moonColor) * 1.35;

    // ── SSR 平面镜像反射 (#9656三轮: 水线支点镜像+全FB不均匀拉伸) ──
    float3 rrMir = float3(rd.x, -rd.y, rd.z);
    // 天空反射 — 物理大气辐射 ×2.0 (旧×1.30标在旧膨胀辐射上, 实测镜像方向亮度比
    // ≈1.5 同源补偿); 色相转瑞利湛蓝 → 水面反射呈真实天蓝色而非灰白
    // #2795: skSkyRadiance 解析链 → LUT 查表 (半球 yaw/pitch 域, 257 列含跨缝
    // 重复列; v=f*127.5/129 顶行免与地平线行混插); A=0 回退解析链
    float3 skyRef;
    if (lutOk > 0.5) {
        float yaw = atan2(rrMir.x, rrMir.z);
        float u = frac(yaw / 6.28318531 + 0.5) * (256.0 / 257.0);
        float f = saturate((asin(saturate(rrMir.y)) + 1.0) / 2.57079637);
        skyRef = skyRadLutTex.SampleLevel(samp, float2(u, f * (127.5 / 129.0)), 0).rgb
                 * 2.0;
    } else {
        skyRef = skSkyRadiance(rrMir, sunDir, turbidity, moonI, moonColor) * 2.0;
    }
    // ── 水线 (SSR 深度/折射基准) ──
    // #2795: waterY 是列 x 的单值函数 — 优先查 W×1 预计算 LUT (每像素 8 次
    // mask 二分 → 1 次查表); LUT 未就绪 (null 采样=0) 回退原逐像素二分。
    // 单连通水域两式严格等价: 原式在 [0,iuv.y] 内二分收敛到的就是列水线;
    // min(iuv.y, wLut) 保持原式 waterY ≤ iuv.y 语义 (dpt=max(iuv.y-waterY,0)
    // 无负深度跳变; 掠射过渡带像素 iuv.y 略高于水线时与原式同样钳 0)。
    float yLo = 0.0, yHi = iuv.y;
    float wLut = waterLutTex.SampleLevel(sampMask, float2(iuv.x, 0.5), 0).r;
    if (wLut > 0.0) {
        yHi = min(iuv.y, wLut);
    } else {
        [unroll] for (int k = 0; k < 8; k++) {
            float ym = 0.5 * (yLo + yHi);
            if (maskTex.Sample(sampMask, float2(iuv.x, ym)).r > 0.5) yHi = ym;
            else yLo = ym;
        }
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
    // #2795: 历史混合带外 (wHist=0, 常态) 免 hist tap — lerp(x,x,0)≡x
    float3 hitCol = skSceneDecode(sceneTex.Sample(samp, imageUVToScreenUV(suv)).rgb);
    if (wHist > 0.001)
        hitCol = lerp(hitCol, skSceneDecode(histTex.Sample(samp, imageUVToScreenUV(suv)).rgb),
                      wHist);
    float3 reflCol = lerp(skyRef, hitCol, edge);
    reflCol = lerp(reflCol, skyRef, distFade * 0.35);
    float3 waterTint = lerp(shallowCol, deepCol, 0.6) * 2.2;
    reflCol *= lerp(float3(1, 1, 1), saturate(waterTint), 0.68) * 0.86;

    // ── #10150 岸坡物理 (CPU EDT 连续距离场): 水深 d=岸距×坡度 ──
    // 连续场根治多层硬边界 (旧逐像素 raymarch 在二值 mask 上量化成级距环带)
    float shoreM = shoreDistTex.Sample(sampMask, iuv).r;   // 有符号 m (水>0)
    float depth = max(shoreM, 0.0) * shoreSlope;           // 水深 m
    float hRef = max(0.5 * waveHeight / shoreSlope, 0.5);  // 破碎带沿宽=H/slope
    float shallow = exp(-depth / hRef);                    // 浅水因子 0..1 连续

    float depthN = saturate((1.0 - exp(-t * 0.0012)) * (1.0 - 0.8 * shallow)
                            + deepMixBias);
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
    // (#2804) 边缘混合底图 — gridMode 分支返回 (oceanDisp, blend) 不消费
    // scene/sceneDyn → 跳过 scrUV 采样与 wobC fbm(网格像素省 3 tap)
    float4 scene = gridMode ? 0.0 : sceneTex.Sample(samp, scrUV);
    float3 bottom = skSceneDecode(sceneTex.Sample(samp, imageUVToScreenUV(refrUV)).rgb);
    float4 pov = 0.0;
    float pa = 0.0;
    // (#2804) partSize.x<=0.5=CPU侧无粒子overlay(折射底部鱼层) — 跳过
    // partTex 采样(空载透明恒等, uniform 分支零发散)
    if (partSize.x > 0.5) {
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

    // ── 直射太阳视色 (#3028) ── sunColor 是 CPU 端灰度强度 (weather_system:
    // 「各 shader 按需自行乘 skSunTransmit」), 旧式海洋直乘灰度 → 晨昏橙色太阳
    // 下耀斑/波峰透光仍白色。现与天空日盘同链: 透射色相 + 晨昏橙红 ramp +
    // 浑浊消光 (方位/高度/浊度/盘径全实时, CB 每帧上传); beamVis = 遮蔽闸,
    // 高浑浊或密云完全遮住太阳时直射项整体归零 (#15358)。
    float beamVis = sunBeamVis();
    float3 sunRGB = skSunViewRGB(sunColor, sunDir.y, turbidity) * beamVis;

    // ── Atlas SSS 透光 ──
    {
        float occlS = cloudOcc;
        float sssH = 0.60 * max(0.0, wsH + waveHeight * 0.35)
                   * pow(max(dot(sunDir, -V), 0.0), 4.0)
                   * pow(0.5 - 0.5 * dot(sunDir, n), 3.0);
        float sssNear = 0.5 * cosV * cosV;
        refrCol += lerp(shallowCol, shallowCol * float3(0.90, 1.15, 0.85), 0.60)
                 * (sssH + sssNear * 0.30) * sunRGB * occlS * clarity
                 * smoothstep(-0.04, 0.03, sunDir.y) * 0.90;
    }

    // ── Fresnel ──
    float F = 0.05 + 0.45 * pow(1.0 - cosV, 5.0);
    F = saturate(F * reflStr * 0.95);

    // ── GGX 太阳/月亮耀斑 (#3028: 色相/亮度/瓣宽实时跟随日面) ──
    float occl = cloudOcc;
    float3 nSpec = normalize(float3(n.x - rip.x * 0.35, 1.0,
                                    n.z - rip.y * 0.35));
    float rough = lerp(0.15, 0.33, 1.0 - distFade);
    // 瓣宽 = 波面粗糙 + 日盘视半径卷积 + 气溶胶 aureole (日盘越大/雾越浓 →
    // 斑面越宽、峰值越低; GGX 归一化自带能量守恒)
    float spread = bodySpread(sunDiskDeg) + hazeSpread();
    float3 spec = sunRGB * ggxSpec(nSpec, V, sunDir,
                                   sqrt(rough * rough + spread * spread))
                * sunGlitter * 0.3 * smoothstep(-0.04, 0.03, sunDir.y) * occl;
    // (#2804) uniform分支: moonI近零(白天)时GGX整链跳过 — 乘积≤0.00066×
    // moonColor 在8bit输出不可见, 跳过数学等价; CB uniform全warp一致零发散
    if (moonI > 0.003) {
        float rm = rough + 0.05;
        spec += moonColor * moonI * ggxSpec(nSpec, V, moonDir,
              sqrt(rm * rm + bodySpread(moonDiskDeg) * bodySpread(moonDiskDeg)))
              * sunGlitter * 0.22 * occl;
    }
    spec = min(spec, float3(5.5, 5.5, 5.5));

    // ── 泡沫 (worley Gerstner回退 / FFT Jacobian 场 + fbm边缘破碎) ──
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

    // #10150 岸边泡沫 = FFT 波场涌现 (非叠加带): 白帽场 (Jacobian 破碎,
    // 随波峰运动) + 浅水破碎超限 brkEx (实际波峰高 max(wsH,0)·2 vs Miche
    // 极限 0.78d — 波峰拍岸经过时超限起沫/随波退去, 完全动态无静态包络;
    // 波高0→brkEx=0+白帽场×0=无泡沫; 缓坡宽带/陡坡窄带自动)。
    // 泡沫量 foamAmt(0~2) = 全场泡沫总闸 (0=无沫; 浅水破碎带随量增强)。
    // #2215 泡沫量级对齐参考项目 (GodotOceanWaves water.gdshader:86
    //   foam_factor = smoothstep(0,1,foam*0.75)*exp(-dist*0.0075) 直 mix):
    // 旧版 FFT 路径额外叠 foamGrain fbm 掩码 × grains 二次掩码 × dayF
    // 三层衰减 (连乘典型 ~0.06) = 泡沫被压成"浪尖少量椭圆斑块"根因;
    // 夜间变暗由 foamLitK 颜色承担 (覆盖范围不随昼夜缩, 物理正确)。
    float foamK = 1.15 * foamAmt;                          // 泡沫量总闸
    float brkEx = 0.0;
    if (shallow > 0.004) {
        float hCrest = max(wsH, 0.0) * 2.0;
        brkEx = saturate(hCrest / max(0.78 * depth, 0.05) - 1.0);
    }
    // #2201 白帽边缘破碎: Jacobian 场经 smoothstep 后边缘过分光滑 (屏幕
    // 上呈光滑椭圆 blob = "贴片感"); fbm ±11% 扰动 mask 输入 → 白帽边缘
    // 破碎化且随波漂移, 呈浮沫形态而非独立面片
    float foamEdgeN = skFbm2(xzW * 2.6 - windXZ * time * 0.04, 2, 2.4, 0.55) - 0.5;
    float crest = (r18.x > 0.5)
        ? smoothstep(0.0, 1.0, fftFoam * 0.75 + brkEx * 1.3 + foamEdgeN * 0.22)
          * exp(-t * 0.0075 / kW0)
          * foamK * lerp(0.5, 1.6, shallow)
        : smoothstep(0.46, 0.24, jacProxy) * patchW * 0.85 * foamK
          * saturate(1.0 - distFade * 0.6);

    float rainFoam;
    if (r18.x > 0.5) {
        rainFoam = smoothstep(0.28, 0.52, -rip.z) * saturate(fftFoam * 1.3)
                 * 0.7;
    } else {
        rainFoam = smoothstep(0.16, 0.45, -rip.z) * patchW;
    }
    // #2990: 交互波高度场只供水面形变, 不作起沫判据(泡沫/交互波解耦);
    // 浮体水线接触沫由 CPU 注入 FFT 沫场(foamBuf)演化, 渲染端零叠加。
    float foam = saturate(crest + rainFoam);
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
    // (#15864) 风暴泡沫压暗门限 0.55→0.80: 面积语义下 0.55=过半天空有云 ≠
    // 风暴 (旧语义 0.55≈遮蔽大半); 大面积+厚 → 泡沫灰暗读作风暴逼近。
    float foamStormF = smoothstep(0.80, 1.0, cloudCover);
    float foamLitK = lerp(1.0, 0.14 + 0.06 * moonI, 1.0 - dayF)
                   * lerp(1.0, 0.52, foamStormF);
    float3 foamCol = lerp(hazeCol, float3(0.73, 0.67, 0.62), 0.60) * foamLitK;
    col = lerp(col, foamCol, saturate(foam));

    // ── 大气透视 (远海混入地平线雾) ──
    float aero = 1.0 - exp(-t * 0.00012 * (1.0 + fogDensity * 5.0));
    col = lerp(col, hazeCol, saturate(aero));

    // ── 色调映射 (#2564 tonemap收口): LDR=显示空间(现行为原样);
    // HDR=输出线性·exposure, ACES 移至统一出口合成, 16F无色带免dither ──
    float3 oceanDisp;
    if (hdrOut > 0.5) {
        oceanDisp = max(col, 0.0) * exposure;
    } else {
        oceanDisp = skTonemap(max(col, 0.0), exposure);
        oceanDisp += skDither(px) / 255.0;
    }

    // ── 边缘融合 (mask 覆盖度→海洋/底图权重; #10112八轮 全GPU mip模糊) ──
    float ef = saturate(edgeFade);
    float blurR = lerp(1.5 / 1024.0, 0.08, ef);
    float mBlur = skMaskBlur(maskTex, sampMask, iuv, blurR);
    float bandLo = lerp(0.30, 0.0, ef);
    float bandHi = lerp(0.70, 0.88, ef);
    float blend = smoothstep(bandLo, bandHi, mBlur);
    // (#2873 风主令#14446④) mask=硬边覆盖度图 (CPU栅格化 255=线框内, 无CPU blur),
    // 宽羽化 mBlur (ef=1 时半径 0.08 UV) 把海洋内容渗到线框**外**的陆地/建筑; 绘制
    // scissor=水域bbox → 越界带在 bbox 顶边被直切 = 图片出现「上下明暗分界线
    // (非线框边界)」(风主暮光档实测 y=bbox顶 ΔL≈7 硬带)。按未模糊覆盖度门控:
    // 线框外 blend=0 (底图原样), 柔化只在线框内侧渐入 (岸线连续淡出语义不变)。
    float mRaw = maskTex.SampleLevel(sampMask, iuv, 0).r;
    blend *= smoothstep(0.01, 0.30, mRaw);
    // #10150 风主令: 边界透明过渡随坡度水深 — 水深→0 (岸线) blend→0
    // (底图岸/滩透出), 水深渐深→不透明。过渡带宽=水深归零带 (~H/slope):
    // 缓坡宽过渡/陡坡窄过渡, 与破碎带物理自洽 (指数吸收 Beer 定律)。
    blend *= 1.0 - exp(-depth / max(0.45 * hRef, 0.3));
    if (obstOn > 0.5) {
        float ob = saturate(obstTex.Sample(sampMask, iuv).r);
        blend *= (1.0 - ob);
    }
    // 混合带动态化 (#风主十五轮): 底图分量 fbm ±18% 流动调制
    // (#2804) gridMode 不消费 sceneDyn → 跳过 wobC fbm(省2 tap/像素)
    float3 sceneDyn;
    if (gridMode) {
        sceneDyn = 0.0;
    } else {
        float wobC = skFbm2(xzW * 1.4 + windXZ * time * 1.8, 2, 2.4, 0.55) - 0.5;
        sceneDyn = scene.rgb * (1.0 + wobC * 0.18 * (0.30 + 0.70 * dayF));
    }
    // #10150 风主令: 泡沫同样随水深透明过渡 (blend 已含 1−exp(−d/0.45hRef))
    // — 泡沫与水面一起在岸线连续淡出, 无独立硬边界 (泡沫含于 oceanDisp)。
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
