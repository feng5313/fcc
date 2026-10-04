
// ============================================================================
// ps_ocean.hlsl — 3A 海洋/湖泊水体 (全分辨率后处理通道)
//
// 水面线框 mask 内以物理化海洋渲染替代原图水面 (水波特效进阶版):
//   Gerstner 多向倍频波 + 程序化细节法线 + 交互波 (水波高度场: 鼠标/雨/声浪)
//   + 屏幕空间平面反射 (绕地平线镜像采样: 反射动态天空+岸上景物)
//   + 折射 (采原图 + 水深吸收/散射) + Schlick Fresnel
//   + GGX 太阳耀斑/月光 + 浪尖/岸边/雨滴泡沫 + 大气透视
// 几何: 与天空同一虚拟相机 (地平线 v=horizonV); 相机高 camH, 水面平面 y=0。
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

Texture2D sceneTex  : register(t0);   // 天空pass后的画面 (折射源)
Texture2D maskTex   : register(t1);   // 水面线框 mask (R8)
Texture2D rippleTex : register(t2);   // 交互波高度场 (RG32F: R=height, 图片UV各向异性空间)
Texture2D obstTex   : register(t3);   // 障碍线框 mask (#9634: 船桥/岸景遮挡水面)
Texture2D histTex   : register(t4);   // 历史帧 (#9642-5: 上一帧全特效画面, SSR反射源)
Texture2D partTex   : register(t5);   // 粒子overlay (#9657: 折射底部水下粒子/鱼群)
Texture2D worleyTex : register(t6);   // worley图集 (#9656二轮: 泡沫形态/演化)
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
// Gerstner 波列 — 多向倍频 (风向中心, 黄金角展开), 返回梯度和波高
// LOD: 远距高频衰减 (亚像素波混叠防护)
// ----------------------------------------------------------------------------
struct WaveSum { float2 grad; float h; float crest; };

WaveSum gerstnerWaves(float2 xz, float dist) {
    WaveSum ws = { float2(0, 0), 0.0, 0.0 };
    int n = (int)clamp(waveLayers, 2.0, 10.0);
    float windAng = atan2(windXZ.y, windXZ.x);
    float L0 = max(waveLength, 1.0);
    float t = time * waveSpeed;
    [loop] for (int i = 0; i < 10; i++) {
        if (i >= n) break;
        float L = L0 * pow(0.58, (float)i);              // 倍频缩短
        float k = 2.0 * SKY_PI / L;
        float w = sqrt(G_ACC * k);
        // 振幅: 长波主导 (JONSWAP 走向), 总体=waveHeight
        float A = waveHeight * 0.42 * pow(L / L0, 0.78);
        // 方向: 绕风向 ±黄金角渐次展开 (多向不规则波场)
        float ang = windAng + ((float)i - (n - 1) * 0.5) * 0.55;
        float2 d = float2(cos(ang), sin(ang));
        // LOD: 该波长在当前距离的像素投影 < ~2px 则衰减
        float lodFade = 1.0 / (1.0 + dist * 0.0016 / L);
        float ph = k * dot(d, xz) - w * t + (float)i * 1.7;
        float s = sin(ph), c = cos(ph);
        float steep = choppy * A * k;
        ws.h += A * s * lodFade;
        ws.grad += d * (A * k * c) * lodFade;
        ws.crest += steep * s * lodFade;                 // 波尖因子 (泡沫)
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
    float h0 = skFbm2(q, 4, 2.5, 0.55);
    float hx = skFbm2(q + float2(e, 0), 4, 2.5, 0.55);
    float hz = skFbm2(q + float2(0, e), 4, 2.5, 0.55);
    return float2(hx - h0, hz - h0) * (-0.30) * fade;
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
    // 3texel 对称差分 (#9657: 与 ripples ps_render 同语义) — 鱼群微尾流
    // 使 HF 充满逐texel微涟漪, 前向2texel差分将其放大成法线粉碎噪点;
    // 对称大步长天然低通 (涟漪pass同款干净), 雨环/鼠标大环保留
    float dt_ = 3.0 / max(rippleRes, 8.0);
    float hP = rippleTex.Sample(samp, saturate(tc + float2(dt_, 0))).r
             - rippleTex.Sample(samp, saturate(tc - float2(dt_, 0))).r;
    float hQ = rippleTex.Sample(samp, saturate(tc + float2(0, dt_))).r
             - rippleTex.Sample(samp, saturate(tc - float2(0, dt_))).r;
    float h0 = rippleTex.Sample(samp, tc).r;
    float2 g = float2(hP, hQ) / (2.0 * dt_);
    // 波幅增强 (#9656二轮-9: ×4观感 0.224 实测法线过锐产生"描边" —
    // 回调 0.15 = 旧 2.7 倍观感) + 钳制收紧 ±1.5 防粉碎
    g = clamp(g, float2(-1.5, -1.5), float2(1.5, 1.5));
    // HF空间梯度 → 图片UV空间 (与 ripples ps_render 同反向修正)
    if (asp < 1.0) g.x /= max(asp, 1e-4);
    else           g.y *= asp;
    return float3(g * rippleStr * 0.15, h0);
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

    float3 rd = skImageUVToRay(iuv, horizonV, fovV, aspect);
    if (rd.y >= -0.0015) return scene;    // 地平线以上: 非水面 (mask误绘保护)

    // ── 水面平面求交 ──
    float t = camH / (-rd.y);             // 距离 (m)
    float2 xz = rd.xz * t;

    // ── 波场法线 ──
    WaveSum ws = gerstnerWaves(xz, t);
    float3 n = normalize(float3(-ws.grad.x, 1.0, -ws.grad.y));
    float2 det = detailNormal(xz, t);
    n = normalize(float3(n.x + det.x, 1.0, n.z + det.y));
    float3 rip = interactionRipple(iuv);
    n = normalize(float3(n.x + rip.x, 1.0, n.z + rip.y));

    float3 V = -rd;
    float cosV = max(dot(-V, n), 0.0);    // 视线与法线夹角余弦

    // ── 天空环境 (反射回退/环境光/雾色) ──
    float3 hazeCol = skHorizonColor(sunDir, turbidity, moonI, moonColor) * 1.35;

    // ── SSR 平面反射 (#9624-5/#9642-5/#9658): 反射射线沿 rr 步进, 世界点逆投
    //    影回画面采样。反射源=历史帧 (上一帧含天空/云/粒子全部动态特效),
    //    无历史时回退当前场景快照; 命中首个非水面像素 = 岸上山体/建筑/前景
    //    景物; 出画/未命中 = 解析大气色续算。
    //    #9658 条带根治: ①步长细化(6+t*0.15→3.5+t*0.08) ②逐像素抖动步进
    //    起点打散离散步聚成的水平条带 ③采样逼近画面边缘(高度拉伸区)淡回
    //    解析天空
    float distFade = 1.0 - exp(-t * 0.0009);        // 远距反射细节收敛
    float3 rr = reflect(rd, n);
    // 反射仰角保底随相机高度抬升 (#9656二轮-8: camH>5m 条带根治) —
    // 仰角下限锁住逆投影命中点远离图片顶部强压缩区 = 限制反射纹理
    // 高度压缩范围; camH=5→0.04rad, 12m→0.096rad (命中点离地平线≥8%fov)
    rr.y = max(rr.y, clamp(camH * 0.008, 0.02, 0.15));
    rr = normalize(rr);
    float3 P = rd * t;                              // 水面命中点 (相机在 y=camH, P=rd*t)
    float stepLen = 3.5 + t * 0.08;                 // 步长随距离增大 (远处粗采样)
    // P += rr * stepLen * skHash12(i.pos.xy * 1.37 + 29.7);  // [A/B验证: 抖动疑似碎屑源]
    float3 skyRef = skSkyRadiance(rr, sunDir, turbidity, moonI, moonColor) * 1.30;
    float3 reflCol = 0.0;
    bool hit = false;
    [unroll] for (int k = 0; k < 12; k++) {
        P += rr * stepLen;
        float2 suv = worldToImageUV(P);
        if (suv.x < 0.0 || suv.x > 1.0 || suv.y < 0.0 || suv.y > 1.0) break;
        if (maskTex.Sample(sampMask, suv).r > 0.5) continue;   // 跳过水面自身(自反射)
        // 注: HLSL 不允许对纹理对象三元选择 (fxc 内部错误崩溃, 4e8762b9
        //     曾致 ps_ocean 编译失败→海洋pass整死+每帧900ms重试);
        //     histOn 为 CB 常量级条件, 显式分支连贯不打散
        float3 hitCol;
        if (histOn > 0.5)
            hitCol = histTex.Sample(samp, imageUVToScreenUV(suv)).rgb;
        else
            hitCol = sceneTex.Sample(samp, imageUVToScreenUV(suv)).rgb;
        // 边缘衰减 (#9658): 逼近画面边缘=逆投影高度压缩区 → 淡回解析天空
        float edge = smoothstep(0.0, 0.10, suv.x) * smoothstep(1.0, 0.90, suv.x)
                   * smoothstep(0.0, 0.12, suv.y) * smoothstep(1.0, 0.88, suv.y);
        reflCol = lerp(skyRef, pow(hitCol, 2.2), edge);
        hit = true;
        break;
    }
    if (!hit) {
        reflCol = skyRef;
    } else {
        // 远距反射细节收敛 (像素密度低 → 远处反射趋近雾化的天空色)
        reflCol = lerp(reflCol, skyRef, distFade * 0.45);
    }
    // 反射混入水体吸收色 (掠射镜面不至于雪白; 波面粗糙度散射部分反射)
    float3 waterTint = lerp(shallowCol, deepCol, 0.6) * 2.2;
    reflCol *= lerp(float3(1, 1, 1), saturate(waterTint), 0.68) * 0.86;

    // ── 折射: 采原图 + 水深吸收 (近岸清/远深蓝) ──
    float shore = 0.0;
    if (shoreFoamW > 0.001) {
        float sw = max(shoreFoamW, 0.004);
        float mB = maskTex.Sample(sampMask, iuv + float2(0, sw)).r;
        float mR = maskTex.Sample(sampMask, iuv + float2(sw, 0)).r;
        float mL = maskTex.Sample(sampMask, iuv + float2(-sw, 0)).r;
        // 靠岸度 — smoothstep软跟软肩 (#9656: 梯度直取的硬边=泡沫带
        // 与水面之间的切割线, S曲线两端零斜率彻底柔化过渡)
        shore = smoothstep(0.02, 0.98, saturate(max(max(m - mB, m - mR), m - mL) * 3.0));
    }
    float depthN = saturate((1.0 - exp(-t * 0.0012)) * (1.0 - shore * 0.8) + deepMixBias);
    // 清澈度全链生效 (#9656二轮-6: 旧公式 clarity 只缩放吸收混合, 近岸恒清
    // → 观感"参数无效"): ①低清澈度强制基础浑浊(近岸也雾) ②折射偏移随
    // 浑浊度增强(毛玻璃感) — clarity=0/1 两端观感对比鲜明
    depthN = max(depthN, (1.0 - clarity) * 0.75);
    float depthAbs = depthN * (1.0 - clarity * 0.95);
    float2 refrOff = n.xz * (0.028 * refrStr) * (1.0 - distFade)
                   * (0.6 + 0.9 * (1.0 - clarity));
    float2 refrUV = saturate(iuv + refrOff);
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
    float3 scatter = absorb * (0.35 + 0.65 * lerp(1.0, dayF, 0.8));
    scatter += hazeCol * 0.20 * (1.0 - clarity);   // 浑浊白化 (悬浮颗粒漫射)
    float3 refrCol = lerp(bottom * lerp(1.0, absorb * 2.6, 0.6), scatter,
                          saturate(depthAbs));

    // ── Fresnel (Schlick, 水F0=0.02) ──
    float F = 0.02 + 0.98 * pow(1.0 - cosV, 5.0);
    F = saturate(F * reflStr * 0.85);

    // ── 太阳/月亮 GGX 耀斑: 高光用平滑法线 (细节波/交互波减半 —
    //    毛细波高光收敛为耀道而非满屏散斑); 远距海面更平滑。
    //    云遮挡: 覆盖率高时直射光被云层散射, 耀斑按覆盖度衰减
    //    (暴风雨 cov=1 → ×0.10, 阴天 0.95 → ×0.15, 多云 0.58 → ×0.40) ──
    float occl = lerp(1.0, 0.10, pow(saturate(cloudCover), 0.7));
    float3 nSpec = normalize(float3(n.x - det.x * 0.6 - rip.x * 0.35, 1.0,
                                    n.z - det.y * 0.6 - rip.y * 0.35));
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

    // ── 泡沫: 浪尖 + 岸边 + 交互波 (雨/声浪) ──
    // #9656二轮: worley 图集形态 (与云层同方案) + 随大波梯度变形 (泡沫贴
    // 波形流动) + 双相位内部慢演化 + 岸界三排波次带 (切割线根治)
    float2 fuv = xz * 0.55 + ws.grad * 0.85;      // 波变形: 梯度扭曲uv
    fuv += windXZ * time * 0.025;                  // 极慢漂 (#9656)
    float3 wn1 = worleyTex.Sample(sampW, fuv).rgb;
    float foamNoise = dot(wn1, float3(0.52, 0.32, 0.16));
    // 内部演化: ~20s 慢乒乓双相位 (泡沫自身缓慢翻新, 非快速流动)
    {
        float tt = abs(frac(time * 0.05) * 2.0 - 1.0);
        float3 wn2 = worleyTex.Sample(sampW, fuv + float2(0.37, 0.71)).rgb;
        foamNoise = lerp(foamNoise, dot(wn2, float3(0.52, 0.32, 0.16)), tt * 0.5);
    }
    // 门限收紧 (#9656二轮实测: worley 合成值分布宽于旧 fbm, 0.30/0.75 门
    // 覆盖过大 → 全水面白花; 0.50/0.88 = 平静湖面波纹为主泡沫点缀)
    foamNoise = smoothstep(0.50, 0.88, foamNoise);
    float crest = smoothstep(0.70, 1.45, ws.crest) * foamNoise;   // 只认高波峰
    crest *= saturate(1.0 - distFade * 0.6);
    // 岸边泡沫三排波次带 (#9656二轮): 按靠岸度分区, 每带独立门控+沿深度
    // 错相呼吸 (涌浪依次拍岸), 外沿带最弱先起 → 渐强到贴岸主带, 全程无
    // 硬切边界; 总幅1.85≈旧单带1.8 (过量修正)
    float bandOut = smoothstep(0.15, 0.40, shore) * 0.35;
    float bandMid = smoothstep(0.40, 0.68, shore) * 0.60;
    float bandIn  = smoothstep(0.68, 0.90, shore) * 0.90;
    float shoreFoam = (bandOut + bandMid + bandIn) * smoothstep(0.10, 0.45, foamNoise)
                    * (0.72 + 0.28 * sin(time * 0.10 - shore * 9.0 + foamNoise * 6.283));
    // 雨滴泡沫: 阈值收紧 (#9657: 只认雨滴的强凹陷 (-h), 鱼群尾流是对称
    // 小幅涟漪不再触发全面白沫; 旧0.05阈值被尾流场全域击穿)
    float rainFoam = smoothstep(0.12, 0.42, -rip.z) * foamNoise;
    float foamRaw = (crest + shoreFoam + rainFoam) * foamAmt;
    // 大尺度羽化: worley 低频通道只做衰减 (0.55~1.0) — 泡沫斑块轮廓
    // 二次柔化但绝不新增覆盖区域 (0 覆盖处仍为 0); 静态 (#9656)
    float feather = smoothstep(0.30, 0.55, worleyTex.Sample(sampW, xz * 0.22).r);
    foamRaw = min(foamRaw, 1.30) * lerp(0.55, 1.0, feather);
    float foam = saturate(foamRaw);
    foam = foam * foam * (3.0 - 2.0 * foam);   // smoothstep 塑形: 两端零斜率

    // ── 合成 (线性) ──
    float3 col = lerp(refrCol, reflCol, F);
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
    col += hazeCol * flashI * 1.6 + reflCol * flashI * F * 2.2;
    float3 foamCol = lerp(hazeCol, float3(0.9, 0.94, 1.0), 0.55) * (0.4 + 0.6 * dayF);
    col = lerp(col, foamCol, saturate(foam));

    // ── 大气透视 (远海混入地平线雾) ──
    float aero = 1.0 - exp(-t * 0.00012 * (1.0 + fogDensity * 5.0));
    col = lerp(col, hazeCol, saturate(aero));

    // ── 色调映射 → 显示空间, mask 边缘柔性融合 ──
    float3 oceanDisp = skTonemap(max(col, 0.0), exposure);
    oceanDisp += skDither(i.pos.xy) / 255.0;
    float bandW = lerp(0.20, 1.10, saturate(edgeFade));   // 范围加倍 (#4)
    float blend = smoothstep(0.5 - bandW * 0.5, 0.5 + bandW * 0.5, m);

    // ── 障碍遮挡 (#9634): 前景物体(船桥/岸景/栏杆 Prop/Face/Ornament线框)
    //    在水面线框内时其轮廓保留原图 — 与天空同一套 Obstacle mask ──
    if (obstOn > 0.5) {
        float ob = saturate(obstTex.Sample(sampMask, iuv).r);
        blend *= (1.0 - ob);
    }
    return float4(lerp(scene.rgb, oceanDisp, blend), scene.a);
}
