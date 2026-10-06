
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
//
// #9656三轮: 应风主指令恢复 4020a78e 的 ALU fbm 形态 (纹理化两轮
// 引入洋葱纹/羽毛/棋盘格/放射条纹伪影) — 在原基底上仅做三处安全增量:
//   ① 风偏移取负 (云沿面板风向漂移, 与雨/浪一致)
//   ② 演化区域随机相位 (双尺度高频场调制, 整层同步胀缩根治)
//   ③ 晨昏金边增强 (clayjohn 式)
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
    float4 r10;  // x=evolve(#9649 云演化), y=云内闪电亮度, zw=闪点dome UV (#2100)
    float4 r11;  // xy=dome块偏移(像素), z=dome尺寸, w=保留 (#2100 dome架构)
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
// 云密度场 — #2100 参考直译 (clayjohn v2 clouds.glsl density() L109-137):
// 基础形状自侵蚀 → 云型高度梯度 → coverage 直乘 → 小尺度侵蚀+高度反转
// → 高度 pow。coverage 低 = 真稀疏 (直乘, 非阈值); density = 消光标度
// (extK 链, 风主认可光影版语义)
// ----------------------------------------------------------------------------
float cloudShape(float3 p) {
    float hf = saturate((p.y - cloudBase) / max(cloudThick, 1.0));

    // 风偏移 (xz): 采样域取 -wind → 云团沿 +windVec 漂移 (与雨/浪同向)
    // #2100 真实 3D 场 (各向同性): 垂直压缩 (×2.5/×4) 会使层内呈整数个
    // 垂直准周期 → 掠射积分亮暗交替 = "横向连续条带"根因 (风主 04:33);
    // 各向同性 6km 下 2366m 层 0.33 周期 = 垂直交流分量最小。垂直读向
    // 由 g 单调剖面 + det 顶部反转承担 (单调不产生周期调制)。
    // 水平真实 3D (advection 视差误差 <2texel/快照)
    float3 q = p - float3(windVec.x, 0.0, windVec.y) * time * 0.22;
    q *= 1.0 / 6000.0;

    // 云型高度梯度 (STRATOCUMULUS 档) + #2100 深度分异: 顶沿 0.40~0.80
    // 随 ~5km 场变化 → 浅饼/厚塔混合 (固定剖面=全天同高度带
    // = "大饼"/"横向分布偏好"根因); 顶截 0.22 顶部渐散
    float gVar = skFbm2(q.xz * 1.2 + 51.7, 2, 2.5, 0.55);
    float topK = lerp(0.40, 0.80, saturate(gVar * 1.7 - 0.30));
    float g = smoothstep(0.02, 0.20, hf) - smoothstep(topK - 0.22, topK, hf);
    if (g <= 0.0) return 0.0;

    // 基础形状 + 自侵蚀 (参考: fbm=n.g·0.625+n.b·0.25+n.a·0.125,
    // base=remap(n.r, -(1-fbm), 1, 0, 1) — R 做 shape, gba 做 fbm 扰动;
    // ALU 等价 = 两序列: n=shape, e=侵蚀 fbm)
    // #2100 质感细碎根修: 4阶最小特征63m < march步长40~70m = 欠采样混叠
    // 碎屑; 3阶(153m) ≥2采样/特征 (参考用mip LOD同理)
    float n = skFbm3P(q, 3, 2.42, 0.55);
    float e = skFbm3P(q * 1.9 + 31.7, 2, 2.45, 0.55);
    float base = skRemap(n, -(1.0 - e), 1.0, 0.0, 1.0);

    // 覆盖率 (#2100 cov响应根修): 参考直译式 wc=cov·(0.30+1.05wb)+阈值
    // 1-wc 在 ALU fbm 值域下高悬 → cov≤0.6 全程无云 (实测 0.0~0.36 屏幕
    // 字节级相同)。改回认可阈值式按 skFbm3P 分布标定 (镜像表):
    // cov=0.05 晴(wisp<1%) / 0.36 疏积云场(~12%体) / 0.7 多云(~58%体) /
    // 1.0 漫覆盖(~77%); macro=大尺度云图分异 (16km, ±0.08 区域差)
    float macro = skFbm2(q.xz * 0.36 + 17.3, 2, 2.5, 0.55);
    float thr = clamp(0.98 - 0.72 * saturate(coverage)
                      + (macro - 0.39) * 0.72, 0.15, 0.97);
    // 云演化 (#9649 延时摄影): 区域相位场调制 = 各云团独立生长/消亡
    // (#2100 机制根修): 旧加性偏移 (base*g+(tt-0.5)*0.28) 被下方 remap
    // 带宽放大 1/0.16=6.25× → evolve 高档快照间 Δbase'≈0.5 = 云团
    // 突现/突灭 (风主"演化跳变")。现: ①浓度=remap 后乘法调制
    // (0.55~1.45, 无阈值硬穿 = 任意速率零 pops); ②形状=thr 轻调制
    // (±0.05 在 0.42 带宽内平滑胀缩)。time=快照冻结时刻
    float evMul = 1.0;
    if (evolve > 0.01) {
        float ph = time * evolve * (5.0 / 60.0);
        float v1 = skFbm2(q.xz * 1.00 + 17.0, 2, 2.7, 0.55);
        float v2 = skFbm2(q.xz * 0.60 + 91.0, 2, 2.7, 0.55);
        float local = frac(ph + v1 * 1.05 + v2 * 0.42);
        float tt = 0.5 - 0.5 * cos(local * 6.2831853);
        evMul = 0.55 + 0.90 * tt;          // 浓度呼吸 (生长变浓/消亡变淡)
        thr = clamp(thr - (tt - 0.5) * 0.10, 0.15, 0.97);   // 形状轻胀缩
    }
    base = skRemap(base * g, thr, thr + 0.42, 0.0, 1.0);
    if (base <= 0.001) return 0.0;

    // #2100 颗粒/细碎根治 (参考 mip LOD 语义): ①侵蚀绝对频率 1km
    // (q·6.0; 参考 small_scale 1km — 云团边界过渡从 3km 锐化到 1km =
    // 分立云团轮廓, 治"横向连续条带"的云体连片); ②幅度随采样距离衰减
    // (>25km 消隐); ③边缘权重 — 核心致密区少蚀边缘多蚀
    // #2100 胶体根修: 侵蚀量 = det·0.52·hf·detailAmp — detailAmp 滑条
    // 低档 (0.09) 时侵蚀 ≈0 → remap 后密度恒 1 = 垂直剖面矩形硬块 =
    // "饼状实心胶体" (CPU 复现实测 hf0.21~0.50 全饱和 1.000)。现拆双项:
    // 基础侵蚀 0.45 (形状固有+边界锐化, 滑条 0 也不塌) + detailAmp·0.35
    float detFade = saturate(1.0 - length(p) / 25000.0);
    float det = skFbm3P(q * 6.0, 2, 2.45, 0.55);
    det = lerp(det, 1.0 - det, saturate(hf * 4.0));
    float eroW = lerp(1.0, 0.5, saturate(base * 1.6));
    float eroAmt = 0.45 + 0.35 * detailAmp;
    base = skRemap(base, det * 0.52 * max(hf, 0.25) * eroAmt * detFade * eroW,
                   1.0, 0.0, 1.0);
    // 浓度演化 (乘法调制, 见上)
    base *= evMul;

    // 高度 pow (参考: pow(base, (1-hf)·0.8+0.5) — 底致密顶絮)
    return pow(saturate(base), (1.0 - hf) * 0.8 + 0.5);
}

// 向光光学深度 (Beer 定律输入)
// #9750 十五轮D 立体感根修 (clayjohn v2 clouds.glsl 同构): 旧 ls=层厚·0.28
// → 6 步总程 1.68×层厚, 采样全部穿出云层的空白/远云区 → 层内所有点的 od
// 近似同值 (实测 od·σ≈3.3 均匀) → beers 链饱和 → 光照只剩均匀环境项 =
// "白天 6~18 点云只会整体亮度变化、无光影立体感"根因。
// 现 ls=层厚·0.09 (6 步=0.54×层厚, 全部在层内) → od 随采样路径在层内的
// 位置真实变化 (顶部薄/底部厚) = 顶亮底暗的空间梯度; 远采样 8×ls 承担
// 大尺度云柱自阴影 (低频明暗分异)。采样次数不变 = 性能零变化。
float lightOpticalDepth(float3 p, float3 L) {
    static const float3 kRV[6] = {
        float3(0.0, 0.0, 0.0),
        float3(-0.506, -0.036, -0.862), float3(-0.325, -0.946, 0.014),
        float3(0.090, -0.274, 0.958),   float3(0.281, 0.424, -0.861),
        float3(-0.169, 0.147, 0.975) };
    float od = 0.0;
    // #2100 风主认可光影版 (00:26"光影有改善"): 参考对齐 — lss=层厚/64
    // (clayjohn v2 L149, 2500m层=39m 局部短步) 保留局部 od 梯度;
    // od 计入消光标度 density·0.0055 (与 extK 同源, #2100 胶体根修同步)
    float ls = cloudThick / 64.0;
    float3 sp = p;
    [loop] for (int i = 0; i < 6; i++) {
        if (i >= (int)lightSteps) break;
        sp += L * ls + kRV[i] * ls * 0.40 * (float)i;   // 锥形扩散偏移
        od += cloudShape(sp) * ls * density * 0.0055;
    }
    // 远采样: 大尺度云柱自遮挡 — #2100 无立体感根修 (风主 04:33): 旧单点
    // 18·ls=666m + 局部 6 步 296m 共 ~1km, 仅覆盖层厚向光程 2.7km 的 36%
    // → 云顶/云底 od 仅差 4% (CPU 实测 0.497 vs 0.517) = 直射光无空间
    // 梯度 = "无光影立体感"。现 3 段×18·ls 共 2km + 局部 ≈ 全层覆盖:
    // 云顶 od≈0.5 (亮) → 云底 od≈4.4 (整柱遮挡暗) = 顶亮底暗体积读向
    // (密度 pow 高度衰减 — 远处只算云柱主体)
    float3 dp = p;
    [loop] for (int k = 0; k < 3; k++) {
        dp += L * (ls * 18.0);
        float dhf = saturate((dp.y - cloudBase) / max(cloudThick, 1.0));
        od += pow(cloudShape(dp), (1.0 - dhf) * 0.8 + 0.5)
            * ls * 2.0 * density * 0.0055;
    }
    return od;
}

float4 main(PS_IN i) : SV_Target {
    // #2100 dome 架构 (参考 cloud_sky.gd: 768² 八面体半球全景纹理, 分块
    // 更新): 本 pass 画的是 dome 的一个子块 — 方向 = skOctDecode(uv)。
    // ⚠️ SV_Position 对 PS 是 RT 绝对坐标 (已含 drawQuadSub viewport 偏移
    // bx/by) — 旧式 (i.pos.xy + r11.xy) 双重偏移使除 (0,0) 外全部块 duv>1
    // → skOctDecode rd.y<0 → 地平线门控清零 = dome 整体空白 (cov 0~0.95
    // 屏幕无云, 0.95 的"阴天感"实为风暴压暗因子) 的根因
    float2 duv = i.pos.xy / r11.z;   // xy=dome绝对像素, z=dome尺寸
    float3 rd = skOctDecode(duv);
    if (rd.y < 0.015) return float4(0, 0, 0, 0);
    float2 iuv = duv;   // 闪电闪点用 dome uv (CPU 端已换算)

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
    // #2100 早晚亮度过量: skSunTransmit 在低仰角(16°)仅衰减 12% (真实
    // 气团 3× 应衰减 ~60%) → 晨昏云与正午同亮 (实测 P50 199/193 vs 188)。
    // 云光照按仰角补偿衰减 (6°→33° 线性 0.6→1.0); sunUp 门控保夜间月光
    // 分支与正午 (≥33°) 不变
    float elevK = lerp(0.60, 1.0, smoothstep(0.10, 0.55, sunDir.y));
    elevK = lerp(1.0, elevK, sunUp);
    float3 L = (sunUp > 0.5) ? sunDir : moonDir;
    // 云光透射色向白偏移 25%: ACES 高亮端色相偏移会把暖白放大成粉橙
    // (太阳盘/光晕仍用原透射色, 仅云光去饱和)
    float3 transmitW = lerp(skSunTransmit(sunDir.y, turbidity),
                            float3(1, 1, 1), 0.25);
    float3 sunLit = sunColor * transmitW * elevK;
    // 月光弱于日光两个量级 (moonColor 已×0.25): 夜云呈暗灰不泛白;
    // 阴天/全覆盖时云层自遮挡 → 直射光+环境光衰减为漫射灰光 (云幕压暗;
    // #9656五轮: 0.42→0.20 — 体积修复后od不再饱和, 需更深幕衰减达成
    // storm天空比晴天暗的物理观感, cov≤0.35时系数=1零影响)
    float occl = lerp(1.0, 0.12, saturate((saturate(coverage) - 0.35) / 0.65));
    float3 lightCol = (sunLit * 1.25 * sunUp
                     + moonColor * moonI * 0.75 * (1.0 - sunUp)) * occl;
    lightCol *= 0.5;   // #2100 认可版: 直射减半回 tonemap 响应区 (sunColor HDR 2.6)
    // 暮光期云底染霞 + 低角度前向散射金边 (修正气团后低仰角透射
    // 为深橙而非 0 → 向阳云缘呈金边 #9); #9656三轮: 带拉宽 (-0.30~0.06)
    // #9656八轮: 下沿再拉宽到-0.45 (风主tod19.2观察点无金边 — 日落后
    // 更深时段云缘仍有余晖镀边)
    float duskGlow = smoothstep(-0.45, 0.06, sunDir.y) * (1.0 - dayF);
    // #2100 早晚亮度过量 (风主01:00): 旧 ·1.1 暖光把晨昏云体整体洗亮
    // (tod7/17 实测云P50 204/196 ≈ 正午197); 0.45 只保低角度余晖不洗体
    lightCol += float3(1.2, 0.45, 0.18) * duskGlow * 0.45;

    // 天空环境光 (云内散射的四周天光)
    float3 ambient = skSkyRadiance(float3(0.0, 0.65, 0.75), sunDir, turbidity,
                                   moonI, moonColor) * elevK;   // 早晚同步衰减 (#2100)

    // 步进 (clayjohn v2 同构: 起点 per-pixel hash 抖动 + 固定步长增长)
    // #9750 十五轮D 网纹闪烁根治: 旧版 = IGN 空间格点抖动 + frameId 逐帧变化
    // + 每步黄金比再抖动。frameId 让每个像素的采样落点逐帧跳动, 在半分辨率
    // RT 上双线性放大后 = 云缘细颗粒逐帧翻动 (风主"边缘网纹状闪烁"根因);
    // IGN 的 52.98·frac() 高频 hash 本身在相邻像素间是白噪, 与逐步抖动相乘
    // 形成网纹状花纹。现: ①抖动只用**空间静态** hash (frameId 移除 → 帧间
    // 完全稳定) ②步长增长确定化 (去逐步随机)。带状伪影由半分辨率双线性
    // 上采样 + ps_sky 末端有序抖动 (skDither) 承担。
    // 近处细步长 (OD/步≤0.8 体积层次) + 沿程指数增长 + 上限厚度·0.12
    // #2100 洋葱层/颗粒 (风主01:00): dtCap 0.25厚(500m)在掠射路径上高度
    // 每步跳 50m (rd.y 0.1) = 280m 渐入带仅 5-6 步 = 量化台阶横带;
    // 0.12 (240m) 步数由 56 上调 72 补偿覆盖 (3d 成本 +0.1ms 级)
    float nSteps = clamp(steps * 1.28, 12.0, 96.0);
    float dt = max(5.0, cloudThick * 0.02);
    float dtCap = max(dt * 2.0, cloudThick * 0.12);
    // #2100 横条纹→颗粒演进: ①白噪 hash 加 rd.y 维 (行去相关) 根治横带,
    // 但逐 texel 白噪 = dome 分辨率积分颗粒; ②现改**平滑值噪声场** (duv·56,
    // 相关长度 ~12 texel, C¹ 双线性) — 相位连续无周期性 = 横带不复发,
    // 相邻 texel 积分噪声相关 = 颗粒软化。⚠️ 无逐快照种子: 种子交错使边缘
    // 积分噪声每周期翻动 = 风主"边缘快速细碎跳变"; march 逐 texel 确定性
    // → 快照间边缘像素级稳定, crossfade 残差仅真实演化
    float ign = skNoise2(duv * 56.0);
    float t = t0 + dt * ign * 1.5;

    float cosT = dot(rd, L);
    // 主相位 (强前向) + 宽相位 (多次散射近似)
    float phaseA = skPhaseHG(cosT, 0.76, -0.18, 0.28);
    float phaseB = skPhaseHG(cosT, 0.32, -0.10, 0.5);
    // #9750 十五轮D: clayjohn v2 三叶 max 相位 (per-pixel 计算, 循环外) —
    // max(HG(0.6), HG(0.4-1.4·太阳仰角), HG(-0.2)): 太阳高时后向叶主导 =
    // 逆光云缘发光/向阳面亮, 太阳低时前向叶主导 = 晨昏金边 (相位随太阳
    // 高度自动切换, 白天立体感的关键; 旧双叶混合在正午过于平坦)
    float gMid = clamp(0.4 - 1.4 * L.y, -0.95, 0.95);
    float phaseC = max(max(skPhaseHG(cosT, 0.6, 0.6, 0.0),
                           skPhaseHG(cosT, gMid, gMid, 0.0)),
                       skPhaseHG(cosT, -0.2, -0.2, 0.0));

    // 云内闪电照亮 (#9656-D/二轮): 闪点为中心高斯晕, 只照亮云体(乘d)并受
    // 累积透射T自遮挡 — 云层内部区域闪亮而非全屏白闪
    float2 fduv = iuv - float2(cflashX, cflashY);
    float3 cloudFlash = float3(1.0, 0.97, 1.0) * cflashI
                      * exp(-dot(fduv, fduv) * 20.0) * 5.0;

    // 消光系数 (#2100 立体感数值根修·二轮): beersT=2e^{-x}(1-e^{-2x})·1.45
    // 在 x<1.5 为非单调段 (powder 谷→峰 0.55→0.81) — 旧 0.0055 标度下
    // 全柱 odS 仅 0.12~1.17 = "越厚越亮"反常段 = 顶暗底亮反向。参考语义
    // sigma_e·层厚·d 量级 ~40·d (云体落峰右单调递减段 = 越厚越暗)。
    // 现标定: 表面薄层 odS≈0.5-1.4 (beersT 0.61~0.81 亮) / 云中 4.5
    // (0.24) / 云底 16 (0.01, 环境光承担) = 顶亮底暗体积梯度;
    // 视消光: 3km 掠射 od≈12 (厚云核不透明) / 边缘 <300m 渐透
    float extK = density * 0.012;
    float3 Lacc = 0.0;
    float T = 1.0;

    [loop] for (int s = 0; s < 96; s++) {
        if ((float)s >= nSteps || T < 0.02) break;
        float3 p = rd * t;
        float d = cloudShape(p);
        if (d > 0.005) {
            float od = lightOpticalDepth(p, L);
            // ── #9750 十五轮D 立体感根修 (clayjohn v2 同构 + 深部补能) ──
            // 旧链: 3 八度(att/gn 互相补偿) × phaseA(视线对齐太阳才高) — 白天
            // 视线偏离太阳时 phaseA≈0.4 把 od 相关项整体压平, 只剩均匀 amb =
            // "6~18点云只有整体亮度变化, 没有光阴立体感"根因。
            // 新链: ①直射 = beersTotal(2·Beer·Powder, clayjohn) × phaseC
            //   (三叶 max, 全方向≥0.5 不塌缩) → 薄缘亮/厚心暗的空间梯度
            // ②深部补能 = exp(-odS·0.28)·宽相位 (多次散射, 云内部不死黑)
            // ③powder 视角门控保留 (顺光看云深部暗边)
            // ── #9656十六轮 立体感数值根修: odS 动态范围 ──
            // 实测推演: sigmaE=7/900 + 层内向光 march(6步·0.09T+远采样) →
            // odS=od·σE 全云压在 0.2~1.2 窄带 → beersT 在该带仅 0.54~0.67
            // (顶/底差 20%) = 白天直射 3.07×均匀 0.55 ≈ 整片等亮白光 =
            // "像强光源在地面"根因 (十五轮D 只挪 od 均值没扩动态范围)。
            // 现: 光照 odS 单独 ×2.2 (σS/σE 解耦 — 视消光 T 仍用 σE, 云
            // 不透明度不变): odS ∈ 0.44~2.6 → beersT 0.16~0.50, 顶/底差
            // 3.1× + 直射 ×1.3 幅度补偿 = 顶亮底暗真实体积梯度
            // 现: 光照 odS 单独 ×1.8 (σS/σE 解耦 — 视消光 T 仍用 σE, 云
            // 不透明度不变): 全层 od 后云顶 odS≈0.9 (beersT 0.75 亮) /
            // 云底 odS≈7.9 (整柱遮挡, beersT≈0 暗部由环境光承担)
            // = 顶亮底暗真实体积梯度; #2100 标度重定 (0.13→0.0055 后 ×3
            // 会使满柱 odS=13 全灭, 降到 ×1.8 梯度落 beersT 工作区)
            float odS = od * 1.8;
            float beersT = 2.0 * exp(-odS) * (1.0 - exp(-odS * 2.0)) * 1.45;
            // 深部补能: odS 大区 beersT→0, 补宽相位项 — 云体深处不死黑
            float3 ms = lightCol * beersT * phaseC
                      + lightCol * exp(-odS * 0.20) * 0.12 * phaseB;
            // Powder 项: 深处增益边缘 (云的"银衬"感)
            // 八轮b(地平线规范): 暗边是视点相关效果 — 仅视线接近光向时
            // 可见(顺光看云); 背光侧不衰减(powderGate渐变无硬切)
            // #9750: 增益深度 2.2→0.55 — 旧值在层内 odS 区间(1~7)恒≈1(饱和),
            // 起不到空间增益作用; 现随层内厚度真实变化
            float powder = 1.0 - exp(-odS * 0.55);
            float powderGate = smoothstep(-0.2, 0.55, cosT);
            powder = lerp(1.0, powder, powderGate);
            float hf = saturate((p.y - cloudBase) / max(cloudThick, 1.0));
            // 环境光: 天空色向灰白偏移 0.62 (云阴影偏灰白, 不返紫蓝);
            // 乘 occl — 全覆盖云幕下天光被遮挡衰减 (E2E storm-sky-dark:
            // 体积修复后od不再饱和, 不乘occl则阴天反而比晴天亮)
            // 九轮: 垂直梯度加强 (云底阴影更深=底暗顶亮的体积读向)
            // 十二轮: 底 0.15→0.05 (风主: 立体感仍不足, 云底近乎剪影)
            // #9744 十五轮: 环境光分两层 (clayjohn v2 同构) — 天空光(冷)与
            // 地面反弹光(暖暗, 地平色×地面反照率)按高度混合: 云底受大地
            // 暖光照亮 = 垂直光结构多一层读向; 旧版单色×hf 因子移除(由
            // 双色 lerp 承担垂直分布)
            float3 ambSky = lerp(ambient, dot(ambient, float3(0.33, 0.33, 0.34)) * 1.35,
                                 0.62);
            float3 ambGnd = skHorizonColor(sunDir, turbidity, moonI, moonColor)
                          * float3(1.0, 0.84, 0.66) * 0.16;
            float3 amb = lerp(ambGnd, ambSky, smoothstep(0.0, 0.55, hf)) * occl;
            // #9656十八轮立体感: 环境光压暗 ×0.72 + 深度梯度加深 — 实测云区
            // 亮/暗对比仅 1.4:1 (3A 参考 ≈2.4:1), 环境项稀释直射/阴影对比 =
            // "6~18点没有光影立体感"持续主因; amb 全局压暗拉对比 (阴天由
            // occl 独立控制不受影响)
            amb *= 0.25;
            // #9656五轮: 晨昏云体环境光压暗 (金边对比根因: 云体与金边同亮=
            // 镀边读不出; 背光剪影化让描线浮起) — duskGlow=0 日/夜精确零改变
            amb *= 1.0 - 0.45 * duskGlow;
            // #9750 十五轮D: 移除 scatter 上的 *phaseA 二次相位乘 — ms 已含
            // 相位 (phaseC 三叶max / phaseB 宽叶); 旧版再乘 phaseA(强前向叶,
            // 白天视线偏离太阳时≈0.4) 把 od 相关项整体压平 = 立体感杀手
            float3 scatter = ms * lerp(1.0, powder, 0.60)
                           * (0.45 + 0.55 * saturate(1.0 - d))   // 十轮: 薄缘亮厚心暗
                           + amb
                           + cloudFlash;   // 云内闪电 (#9656)
            // ── 银边 silver lining (#9624-9, 参考 clayjohn/godot 云 demo):
            //    云体朝光侧薄缘 (局部密度低 + 视线近太阳) 前向散射增强 —
            //    低角度日光 (晨昏) 时薄缘被染成金边勾出云轮廓。
            //    #9656三轮增强: 触发带加宽 (1-d*2.2) + 前向叶展宽 (fwd^4)
            //    + 增益 3.2 — 晨昏云缘醒目金边 ──
            //    #9656五轮: 四轮版(fwd^2+phaseA地板+平坦常数)日间中角度银边
            //    放大10~40倍=云缘全线炸白碎纸化, 已回退。金边改纯加性扩展:
            //    光源直取日光透射色(绕occl/sunUp衰减 — 日落光源弱才是金边
            //    不可见真因) + duskGlow门控(=0时精确为零, 日间观感同基线)
            //    + fwd^2·phaseA地板放宽视线对齐(日落太阳贴地平线, 高云夹角大)
            float edgeThin = saturate(1.0 - d * 2.2);
            float fwd = pow(saturate(cosT), 4.0);
            float3 silver = lightCol * edgeThin * fwd
                          * (0.55 + 3.2 * duskGlow) * phaseA;
            // 金边轮廓: (1-5d)^3 外缘薄环 → 描线式金边 (非柔光晕/非整面暖洗)
            // #9656五轮b: cosT^1.5纯乘在相机背对落日时=0 — 改温和门控
            // 0.35+0.65·cosT: 背日侧仍有35%金边, 朝日侧满额前向散射
            // #9656八轮: 幅度增强(tod19.2观察无效果, 常数2.6→4.2峰18→22)
            // #9656九轮: 过曝回调 (风主: 云层过亮过曝 — 4.2/22把薄缘全程推
            // 饱和成洗亮; 描线金边=低常数窄环, 云体明暗主导层次)
            silver += (skSunTransmit(sunDir.y, turbidity) * 3.0
                     + float3(1.0, 0.42, 0.10) * 1.7)
                    * pow(saturate(1.0 - d * 5.0), 3.0)
                    * ((0.35 + 0.65 * saturate(cosT)) * 9.0 * duskGlow)
                    * max(phaseA, 0.55);
            // #9656十三轮b(立体感第二项): 视线厚度明暗 — viewOd=-ln(T)为到达
            // 当前采样点的累积视光学厚度; 权重=表面满亮, 深入云体后降35%+
            // 云团读向=边缘亮心暗的球状体积感 (T自衰减之外的额外深度梯度)
            float viewOd = -log(max(T, 1e-4));
            float thickShade = lerp(0.40, 1.0, exp(-viewOd * 0.35));
            Lacc += T * (scatter * thickShade + silver) * extK * d * dt;
            T *= exp(-d * extK * dt);
        }
        // #9750 十五轮D二改: 完全确定步进 (t+=dt) 实测产生水平横条纹 —
        // 同一图像行 rd.y 相同 → 步长表相同 → 采样相位沿行相干 = 密度场
        // 条纹被半分辨率 RT 拉直成横带。恢复逐步变步长但用**静态** ign
        // (per-pixel 固定随机, 黄金比低差异序列去行相干), 均值仍=1.0,
        // 帧间完全稳定 (无 frameId → 不闪)
        t += dt * (0.82 + 0.36 * frac(ign * 7.31 + float(s) * 0.618034));
        dt = min(dt * 1.045, dtCap);   // 自适应: 沿程指数增长封顶 (近细远粗)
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
