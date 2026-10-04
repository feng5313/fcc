
// ============================================================================
// ps_clouds.hlsl — 体积云 Raymarch (半/低分辨率通道)
//
// 输出 RT (RGBA16F): rgb = 累积散射辐射 L (线性, 含云后天空透过率),
//                    a   = 遮挡度 (1 - 透射率 T)。合成式: C = skyBase*T + L。
//
// 算法 (3A 标准实践, 参考 Horizon: Zero Dawn / Wrenninge 多散射八度 / Frostbite):
//   - 云层平板 [cloudBase, cloudBase+thickness], 风切变多层 FBM 域扭曲
//   - 覆盖率 remap 塑形 + 高度剖面 (积云圆顶) + 细节侵蚀 (边缘消蚀)
//   - 光照: 向光 March (Beer-Powder) + 双叶 HG 相位 + 多散射八度近似
//         + 天空环境光 (高度渐变) + 月光/暮光
//   - 帧间随机抖动起始步长 (去带状), 远距淡出 (大气透视)
// ============================================================================
#include "hlsl/common/sky_common.hlsl"

cbuffer CB : register(b0) {
    float4 r0;   // xy=imageCenter(DX像素), zw=imageDisp(DX像素)
    float4 r1;   // xy=cosSin(图片旋转), z=horizonV, w=fovV(弧度)
    float4 r2;   // x=aspect, y=time(秒), z=cloudBase(m), w=cloudThickness(m)
    float4 r3;   // x=coverage, y=density, z=detailAmp, w=steps
    float4 r4;   // xy=windVec(世界xz m/s), z=lightSteps, w=noiseScale
    float4 r5;   // xyz=sunDir, w=dayFactor
    float4 r6;   // xyz=moonDir, w=moonIntensity
    float4 r7;   // xyz=sunColor, w=turbidity
    float4 r8;   // xyz=moonColor, w=distFadeKm
    float4 r9;   // xy=屏幕尺寸(DX), z=frameId(抖动), w=远裁剪km
    float4 r10;  // x=evolve(#9649 云演化), y=云内闪电亮度, zw=闪点图片UV (#9656)
};
#define imageCenter   r0.xy
#define imageDisp     r0.zw
#define cosSin        r1.xy
#define horizonV      r1.z
#define fovV          r1.w
#define aspect        r2.x
#define time          r2.y
#define cloudBase     r2.z
#define cloudThick    r2.w
#define coverage      r3.x
#define density       r3.y
#define detailAmp     r3.z
#define steps         r3.w
#define windVec       r4.xy
#define lightSteps    r4.z
#define noiseScale    r4.w
#define sunDir        r5.xyz
#define dayF          r5.w
#define moonDir       r6.xyz
#define moonI         r6.w
#define sunColor      r7.xyz
#define turbidity     r7.w
#define moonColor     r8.xyz
#define distFadeKm    r8.w
#define screenSize    r9.xy
#define frameId       r9.z
#define farKm         r9.w
#define evolve        r10.x
#define cflashI       r10.y
#define cflashX       r10.z
#define cflashY       r10.w

struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

// 屏幕像素 → 图像 UV (与 ripples/sway 同一公式)
float2 pixelToImageUV(float2 px) {
    float2 d = px - imageCenter;
    float2 l = float2(cosSin.x * d.x + cosSin.y * d.y,
                      -cosSin.y * d.x + cosSin.x * d.y);
    return float2(l.x / max(imageDisp.x, 1e-3) + 0.5,
                  l.y / max(imageDisp.y, 1e-3) + 0.5);
}

// ----------------------------------------------------------------------------
// 云密度场 — 域扭曲 FBM + 覆盖率 remap + 高度剖面 + 细节侵蚀
// ----------------------------------------------------------------------------
float cloudShape(float3 p) {
    float hf = saturate((p.y - cloudBase) / max(cloudThick, 1.0));
    // 积云剖面: 底部渐入, 顶部圆顶收拢
    float hp = smoothstep(0.0, 0.14, hf) * smoothstep(1.0, 0.38, hf);
    if (hp <= 0.0) return 0.0;

    // 风偏移 (xz) + 轻微时间抬升演化; 漂移增益 4×: 物理风速(米/秒)在
    // 千米级云场尺度上肉眼近乎静止, 放大后肉眼可见持续飘动 (#6)
    float3 q = p + float3(windVec.x, 0.0, windVec.y) * time * 4.0;
    q *= noiseScale;

    // 域扭曲: 低频形态场扭曲主 FBM 采样域 → 卷积状结构 (静态场;
    // 原时漂加速曾产生整体正弦扭动感, 已移除 #9656)
    float2 warp = float2(skFbm2(q.xz * 0.28 + time * 0.006, 3, 2.6, 0.55),
                         skFbm2(q.xz * 0.28 + 7.3 - time * 0.005, 3, 2.6, 0.55)) - 0.44;
    float3 wq = q + float3(warp.x, warp.y * 0.35, warp.y) * 2.4;

    // 内部演化 (#9649/#9656): 两个静态相位场乒乓交叉淡化 — 云体原地
    // 生长/消亡 (延时摄影翻滚), 无方向平移/无正弦扭曲; evolve=0 走单
    // 采样路径 = 旧观感字节等效
    float shape = skFbm3(wq, 5, 2.42, 0.52);
    if (evolve > 0.01) {
        float3 wq2 = wq + float3(37.7, 11.3, 53.1);   // 大偏移去相关第二相位
        float ph = time * evolve * (1.0 / 60.0);      // evolve=1: 每分钟一轮
        float tt = abs(frac(ph) * 2.0 - 1.0);          // 0→1→0 乒乓
        shape = lerp(shape, skFbm3(wq2, 5, 2.42, 0.52), tt);
    }
    // 覆盖率→密度阈值: fbm 分布均值≈0.50, c=0.62 时阈值≈均值
    // (c=0 → 全无云; c=1 → 全覆盖); remap 带宽 0.20 控制云体饱满度
    float thr = clamp(0.46 + (0.62 - saturate(coverage)) * 0.8, 0.05, 0.95);
    float d = skRemap(shape, thr, thr + 0.20, 0.0, 1.0);
    d *= hp;
    if (d <= 0.004) return 0.0;

    // 细节侵蚀: 高频 FBM 消蚀边缘 (weathering, Guerrilla 式 remap) —
    // detailAmp 控制侵蚀量 (0=无, 1=标准, 2=絮状)
    if (detailAmp > 0.01) {
        float det = skFbm3(wq * 5.3 + float3(0.0, time * 0.02, 0.0), 3, 2.45, 0.55);
        d = skRemap(d, det * 0.30 * detailAmp, 1.0, 0.0, 1.0);
    }
    // 锐化: smoothstep 曲线 → 团块边缘清晰 (去雾感)
    d = saturate(d);
    d = d * d * (3.0 - 2.0 * d);
    return d * density;
}

// 向光光学深度 (Beer 定律输入)
float lightOpticalDepth(float3 p, float3 L) {
    float od = 0.0;
    float ls = cloudThick * 0.28;   // 每步跨 ~1/4 层厚
    float3 sp = p;
    [loop] for (int i = 0; i < 6; i++) {
        if (i >= (int)lightSteps) break;
        sp += L * ls;
        od += cloudShape(sp) * ls;
    }
    return od;
}

float4 main(PS_IN i) : SV_Target {
    float2 iuv = pixelToImageUV(i.pos.xy);
    if (any(iuv < 0.0) || any(iuv > 1.0)) return float4(0, 0, 0, 0);

    float3 rd = skImageUVToRay(iuv, horizonV, fovV, aspect);
    if (rd.y < 0.015) return float4(0, 0, 0, 0);   // 地平线下无云

    // 云层平板相交 (相机 y=0)
    float t0 = cloudBase / rd.y;
    float t1 = (cloudBase + cloudThick) / rd.y;
    float farM = farKm * 1000.0;
    if (t0 > farM) return float4(0, 0, 0, 0);
    t1 = min(t1, farM);

    // 光源: 太阳为主, 夜间/太阳落下切换月光
    // sunUp 用宽过渡 (-0.14→0.04): 切换点附近太阳贡献已≈0 (修正后的气团
    // 模型使低仰角透射自然衰减), 方向切换无可见跳变 (#9625);
    // 云层海拔高 — 日落后仍受照 ~10° (太阳对云未落)
    float sunUp = smoothstep(-0.14, 0.04, sunDir.y);
    float3 L = (sunUp > 0.5) ? sunDir : moonDir;
    // 云光透射色向白偏移 25%: ACES 高亮端色相偏移会把暖白放大成粉橙
    // (太阳盘/光晕仍用原透射色, 仅云光去饱和)
    float3 transmitW = lerp(skSunTransmit(sunDir.y, turbidity),
                            float3(1, 1, 1), 0.25);
    float3 sunLit = sunColor * transmitW;
    // 月光弱于日光两个量级 (moonColor 已×0.25): 夜云呈暗灰不泛白;
    // 阴天/全覆盖时云层自遮挡 → 直射光衰减为漫射灰光 (云幕压暗)
    float occl = lerp(1.0, 0.42, saturate((saturate(coverage) - 0.35) / 0.65));
    float3 lightCol = (sunLit * 1.25 * sunUp
                     + moonColor * moonI * 0.75 * (1.0 - sunUp)) * occl;
    // 暮光期云底染霞 + 低角度前向散射金边 (修正气团后低仰角透射
    // 为深橙而非 0 → 向阳云缘呈金边 #9)
    float duskGlow = smoothstep(-0.24, 0.02, sunDir.y) * (1.0 - dayF);
    lightCol += float3(1.2, 0.45, 0.18) * duskGlow * 1.1;

    // 天空环境光 (云内散射的四周天光)
    float3 ambient = skSkyRadiance(float3(0.0, 0.65, 0.75), sunDir, turbidity,
                                   moonI, moonColor);

    // 步进 (帧间抖动去带状; 步长随距离拉伸)
    float nSteps = clamp(steps, 12.0, 96.0);
    float dt = max((t1 - t0) / nSteps, cloudThick * 0.06);
    float jitter = skHash12(i.pos.xy + frameId * 17.13) ;
    float t = t0 + dt * jitter;

    float cosT = dot(rd, L);
    // 主相位 (强前向) + 宽相位 (多次散射近似)
    float phaseA = skPhaseHG(cosT, 0.76, -0.18, 0.28);
    float phaseB = skPhaseHG(cosT, 0.32, -0.10, 0.5);

    // 云内闪电照亮 (#9656-D): 闪点为中心高斯晕, 只照亮云体(乘d)并受
    // 累积透射T自遮挡 — 云层内部区域闪亮而非全屏白闪
    float2 fduv = iuv - float2(cflashX, cflashY);
    float3 cloudFlash = float3(1.0, 0.97, 1.0) * cflashI
                      * exp(-dot(fduv, fduv) * 26.0) * 3.2;

    // 消光系数 (1/m): 真实积云 ~0.02-0.06/m; 密度d为0~1归一化
    float sigmaE = 0.045;
    float sigmaS = 0.045;   // 云滴散射/消光比≈1
    float3 Lacc = 0.0;
    float T = 1.0;

    [loop] for (int s = 0; s < 96; s++) {
        if ((float)s >= nSteps || T < 0.02) break;
        float3 p = rd * t;
        float d = cloudShape(p);
        if (d > 0.005) {
            float od = lightOpticalDepth(p, L);
            // 多散射八度 (Wrenninge): a^n 衰减 + b^n 增益 + 相位逐级展宽
            // od=sigmaE·path: 厚云 od~20 → beer1≈0, 低阶全灭;
            // b≈1.15 (>1) 让高阶 octaves 补回深部能量 (od=8 → Σ≈0.87 亮核,
            // od=20 → Σ≈0.31 暗部渐变) — 双衰减(a<1,b<1)会使云内部发黑
            float3 ms = 0.0;
            float att = 1.0, gn = 1.0;
            [unroll] for (int n = 0; n < 3; n++) {
                float beer = exp(-od * sigmaE * att);
                ms += lightCol * beer * gn * phaseB;
                att *= 0.25; gn *= 1.15;
            }
            // Powder 项: 深处增益边缘 (云的"银衬"感)
            float powder = 1.0 - exp(-od * sigmaE * 2.2);
            float hf = saturate((p.y - cloudBase) / max(cloudThick, 1.0));
            // 环境光: 天空色向灰白偏移 0.62 (云阴影偏灰白, 不返紫蓝)
            float3 amb = lerp(ambient, dot(ambient, float3(0.33, 0.33, 0.34)) * 1.35, 0.62);
            float3 scatter = ms * lerp(1.0, powder, 0.40) * phaseA
                           + amb * (0.30 + 0.70 * hf)
                           + cloudFlash;   // 云内闪电 (#9656)
            // ── 银边 silver lining (#9624-9, 参考 clayjohn/godot 云 demo):
            //    云体朝光侧薄缘 (局部密度低 + 视线近太阳) 前向散射增强 —
            //    低角度日光 (晨昏) 时薄缘被染成金边勾出云轮廓。
            //    edgeThin: 更薄才触发 (d*4); 晨昏权重适中防整层白墙 ──
            float edgeThin = saturate(1.0 - d * 4.0);
            float fwd = pow(saturate(cosT), 10.0);
            float3 silver = lightCol * edgeThin * fwd
                          * (0.35 + 1.6 * duskGlow) * phaseA;
            Lacc += T * (scatter + silver) * sigmaS * d * dt;
            T *= exp(-d * sigmaE * dt);
        }
        t += dt;
    }

    // 远距大气透视: 远处云混入地平线色 (薄雾感)
    float distKm = t0 / 1000.0;
    float fade = saturate(distKm / max(distFadeKm, 1.0));
    float3 hazeCol = skHorizonColor(sunDir, turbidity, moonI, moonColor);
    float hazeT = 1.0 - fade * 0.55;
    Lacc = lerp(Lacc, hazeCol * (1.0 - T), 1.0 - hazeT);
    T = lerp(T, 1.0 - (1.0 - T) * 0.45, fade * 0.6);

    return float4(Lacc, 1.0 - T);
}
