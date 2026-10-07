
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

// #2100 云噪声 3D 纹理 (dx11_sky 启动 CS 烘焙 128³ + 全链 mip):
// 参考 clayjohn v2 large/small_scale 3D 资产的程序化等价 — R=Perlin-
// Worley 基础形状 (细胞云团轮廓), GBA=worley octaves (4/8/16 周期/纹理
// = 侵蚀 fbm: g·0.625+b·0.25+a·0.125 参考同权)。ALU perlin 无细胞结构
// = 云团 blob 化 ("和参考没一毛钱关系"的形态学根源)。
// 128³ 纹素 = 12.5km 基础域 (参考 large_scale 量级); mip 供距离 LOD。
Texture3D cloudNoiseT : register(t7);
SamplerState sampCN : register(s3);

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

    // 风偏移: 采样域取 -wind → 云团沿 +windVec 漂移 (与雨/浪同向)。
    // #2100 风速标度统一: march ×1.0 = 合成端 advection ×1.0 (零跳变)
    float3 q = p - float3(windVec.x, 0.0, windVec.y) * time;
    q *= 1.0 / 6000.0;
    // 3D 纹理域: 128³ = 12.5km (q 单位 6km → ×0.48 = 1 周期/12.5km)
    float3 nq = q * 0.48;

    // ── 天气图 (参考 weather_noise 16.7km 两场) ──
    // #2100 风速全速 (风主: 实际漂移≈参数/10 严重不符 — 旧3%慢漂砍的是宏
    // 覆盖岛=肉眼追踪的运动主体; 云团必须按面板风速过顶)
    float2 wq = (p.xz - windVec * time) / 6000.0;
    // 演化 (#9649→#2100 流形): 变形场平移 (evolve=2.6时 ~40s/特征可见生长
    // 消融, 非周期无呼吸; 旧振幅cos=全场同步呼吸已删)
    float2 morph = float2(skFbm2(wq * 0.55 + time * 0.05 * evolve + 5.2, 2, 2.5, 0.55),
                          skFbm2(wq * 0.55 - time * 0.04 * evolve + 9.7, 2, 2.5, 0.55)) - 0.44;
    float2 wdq = (wq + morph * 0.8) * 1.20;
    // 云型场: cloudType 0=STRATUS 扁层云 / 0.5=STRATOCUMULUS / 1=CUMULUS
    // 高塔 — #2100 参考weather.bmp R通道实测 [0.59,0.91]μ0.748 (窄幅, 无
    // stratus) → 本场从ALU fbm重映射到同窄幅: 消除stratus梯度水平条纹
    // #2100 参考weather纹理特征尺度 2-6km → 场单元 5km (视野内多团块/晴隙并存)
    float wType = skFbm2(wdq + 3.3, 2, 2.5, 0.55);
    float cloudType = saturate(0.59 + (wType - 0.25) * 1.2);
    float wS = 1.0 - saturate(cloudType * 2.0);
    float wSC = saturate(1.0 - abs(cloudType - 0.5) * 2.0);
    float wC = saturate(cloudType - 0.5) * 2.0;
    float4 grad = float4(0.02, 0.05, 0.09, 0.11) * wS
                + float4(0.02, 0.20, 0.48, 0.625) * wSC
                + float4(0.01, 0.0625, 0.78, 1.0) * wC;
    float g = smoothstep(grad.x, grad.y, hf) - smoothstep(grad.z, grad.w, hf);
    if (g <= 0.0) return 0.0;

    // 基础形状 + 自侵蚀 (#2100 3D 纹理): R=PW 形状, GBA=worley fbm 侵蚀
    // (参考 L117-122: fbm=g·0.625+b·0.25+a·0.125; base=remap(R, -(1-fbm),1))
    float4 nT = cloudNoiseT.SampleLevel(sampCN, nq, 0.0);
    float n = nT.r;
    float e = nT.g * 0.625 + nT.b * 0.25 + nT.a * 0.125;
    float base = skRemap(n, -(1.0 - e), 1.0, 0.0, 1.0);

    // ── coverage — #2100 参考直译 (clouds.glsl L123-125) ──
    // weather_coverage = coverage · weather.b; remap(base·g, 1-wc, 1)·wc
    // 旧 thr=0.80-0.65·wcEff 是按已损坏纹理(平场0.108)标定的错误映射 —
    // 烘焙修复后 R=PW μ0.63/G μ0.71 (与 Python 模拟一致), 直接用参考式
    // #2100 [实验] 禁用硬门控: 真纹理的PW细胞自带聚类 (旧"弥散无团"是
    // 平场纹理无细胞所致), 掠射视线穿门控单元=瓦片伪影 (cloud_v14)
    // #2100 覆盖场宽幅化 (云团分立/蓝天隙根修): 参考weather.b实测 μ0.577
    // 全幅 [0.07,1.0] p25-p75 [0.49,0.68] — 空间巨变 = 大团密云区与晴空区
    // 分立。对比拉伸 (fbm2 μ0.3875 σ0.08 → 输出 μ≈0.55 p5≈0.16 p95≈0.94);
    // 尺度1.20 = 5km 单元; 采样域=wdq 慢漂+演化流形 (同 wType)
    float wb = saturate((skFbm2(wdq + 77.7, 2, 2.5, 0.55) - 0.19) * 2.8);
    // #2100 覆盖率语义 (风主: cov拉满有明显空洞): wb 低谷区 (fbm→0) 使
    // wc=1·0=0 → remap 门限=1 → base=0 = 空洞。cov² 渐进满铺: cov=1 时
    // wb≡1 无洞, cov0.3(默认) 仅 9% 偏移 = 低覆盖观感不变
    wb = lerp(wb, 1.0, saturate(coverage) * saturate(coverage));
    float wc = saturate(coverage) * wb;
    base = skRemap(base * g, 1.0 - wc, 1.0, 0.0, 1.0);
    // #2100 覆盖率≠密度 (风主: 提高覆盖率不应该提高密度): 旧 base·wc 使
    // cov→1 局地密度→饱和 (厚重/黑)。密度幅度封顶 0.35, 填充由 remap
    // 门限承担 — cov 高只加填充区域, 不加单点厚度
    base *= min(wc, 0.35);

    // ── detail 侵蚀 (#2100 参考small_scale同构): 高频域 ×2.88 ──
    // #2100 R通道入detail fbm (参考 worlnoise.bmp R=PW花椰菜参与 hfbm=
    // r·0.625+g·0.25+b·0.125) — 旧GBA纯worley=直裂隙无胞状 = "胶体"主因;
    // 垂直上升流 40m/s + 演化churn (detail域额外演化平移=形状翻涌)
    float3 qd = q * 2.88;
    qd.y -= time * 40.0 / 12500.0 * 2.88;
    qd.xz += time * evolve * 0.018 * float2(0.31, 0.25);
    float4 dT = cloudNoiseT.SampleLevel(sampCN, qd, 0.0);
    float det = dT.r * 0.625 + dT.g * 0.25 + dT.b * 0.125;
    det = lerp(det, 1.0 - det, saturate(hf * 4.0));
    // #2100 detFade 0.4地板+40km衰减: 旧 1-len/25000 使可见地平带(10-30km)
    // 细节侵蚀≈0 = 光滑透镜blob; 16F纹理+dome1152²下保留40%细节不闪
    float detFade = max(0.4, saturate(1.0 - length(p) / 40000.0));
    // 侵蚀强度: 参考 hfbm·0.4·hf 满额; detailAmp滑条 0.75~1.75 增益带
    // (风主观值0.09 → ×0.84 ≈ 参考强度; 旧0.6~1.2带在0.09处仅0.65过弱)
    base = skRemap(base, det * 0.4 * hf
                        * lerp(0.75, 1.75, saturate(detailAmp)) * detFade,
                   1.0, 0.0, 1.0);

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
    // #2100 参考直译 (clayjohn v2 L186-204): cd = 6 步密度和 + 远采样
    // pow 密度; od = density·cd·lss·3 — 薄缘 odS~0.3-1 (beers_total
    // 0.67-0.47 亮环) / 云体 odS>3 (→0.1) = 锐利边缘对比 = 立体感主源
    // (旧 0.012 标度下全云 odS 0.1~2.6 宽平区 = 无明暗结构 = "无立体")
    float ls = cloudThick / 64.0;
    float cd = 0.0;
    float3 sp = p;
    [loop] for (int i = 0; i < 6; i++) {
        if (i >= (int)lightSteps) break;
        sp += L * ls + kRV[i] * ls * (float)i;   // 锥形扩散 (参考同式)
        cd += cloudShape(sp);
    }
    // 远采样 (参考 L195: 18·lss 单点, 密度 pow 高度衰减)
    float3 dp = p + L * (ls * 18.0);
    float dhf = saturate((dp.y - cloudBase) / max(cloudThick, 1.0));
    cd += pow(cloudShape(dp), (1.0 - dhf) * 0.8 + 0.5);
    // #2100 光od ×3 (0.2→0.6): 掠射相机视路(10-30km)>>光路(~0.5×层厚),
    // 视od饱和而光odS仅~0.8 → 云面明暗无对比=实心胶体主因; ×3 后
    // odS 2~3 (核心暗/薄缘亮) = 表面立体读向 (参考仰视相机无此不对称)
    // #2100 光od与视od同标度 (物理一致): 视 extK 0.20→0.023 重标定后
    // 保持 9:1 掠射补偿比例不变 (0.60→0.069); 高端 densGain 同步 (浓云深影)
    return density * 0.069 * lerp(1.0, 4.0, smoothstep(0.5, 1.0, density))
         * cd * ls * 3.0;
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
    // #2100 覆盖率不压暗光照 (风主: >0.6 使天空变黑完全是狗屎 — 0.6 已
    // 满铺足够, 更高只该更满不该变黑): 删 occl×0.12 阴天压暗链, 恒 1.0
    float occl = 1.0;
    float3 lightCol = (sunLit * 1.25 * sunUp
                     + moonColor * moonI * 0.75 * (1.0 - sunUp)) * occl;
    lightCol *= 0.5;   // #2100 认可版: 直射减半回 tonemap 响应区 (sunColor HDR 2.6)
    // 暮光期云底染霞 + 低角度前向散射金边 (修正气团后低仰角透射
    // 为深橙而非 0 → 向阳云缘呈金边 #9); #9656三轮: 带拉宽 (-0.30~0.06)
    // #9656八轮: 下沿再拉宽到-0.45 (风主tod19.2观察点无金边 — 日落后
    // 更深时段云缘仍有余晖镀边)
    // #9656 金边错乱根修 (风主: 月出时云反而有金边): 旧带 (-0.45,0.06) 太
    // 宽 — 太阳沉到 -0.29 仍 0.23 金边 (配合夜深不足 = 月出金边错乱);
    // 收窄 (-0.15,0.05) = 只在日出日落紧邻时段, 夜间太阳深沉后精确零
    float duskGlow = smoothstep(-0.15, 0.05, sunDir.y) * (1.0 - dayF);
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

    // 视/光消光统一标度 K=0.2 (#2100 参考场值域对齐): 参考链 od=density·d·路径
    // (density默认0.05, d~0.1) → 垂直od≈12; 我们 R 修复后 d~0.02-0.10 (参考
    // 同量级), extK=density·0.2 在风主0.6下: 垂直od≈10/光odS≈2.8 = 实心云团
    // +薄缘亮环。旧 0.02 系数为旧大值场(0.3-0.5)标定, 新场下 od 0.65=半透明
    // 淡雾 (field_sim.py 仿真: 不透明占比0%)
    // #2100 密度滑条全域重标定 (风主: 密度0.05云层仍然太厚重): 旧 0.20
    // 标定下 density=0.05 垂直 od≈4.3 (e^-4.3=0.013) = 最低档仍不透明,
    // 滑条全域只有"厚→极厚"无薄纱区。新 0.023: 0.05→od≈0.5 薄纱透光 /
    // 0.3(默认)→od≈3 立体 / ≥0.5 高端×4 平滑增益 (风主: 拉满不够厚实 —
    // 线性 od(1.0)≈7 仍偏透, ×4 后 od≈33 浓云厚实); 低段≤0.5 精确不变
    float densGain = lerp(1.0, 4.0, smoothstep(0.5, 1.0, density));
    float extK = density * 0.023 * densGain;
    float3 Lacc = 0.0;
    float T = 1.0;

    [loop] for (int s = 0; s < 96; s++) {
        if ((float)s >= nSteps || T < 0.02) break;
        float3 p = rd * t;
        float d = cloudShape(p);
        if (d > 0.005) {
            float od = lightOpticalDepth(p, L);
            // ── #2100 参考直译 (clayjohn v2 L201-204) ──
            // od=density·cd·lss·3 已在 lightOpticalDepth 内; beers_total
            // = 2·Beer·Powder 直接用 od — 薄缘(odS<1)亮环 0.47~0.67 /
            // 云体(odS>3)→0.1 = 锐利明暗对比(立体感主源)。旧链 odS 全云
            // 0.1~2.6 宽平区(beersT 0.16~0.75 缓变) = 无明暗结构平面感
            float odS = od;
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
                            + amb
                            + cloudFlash;   // 云内闪电 (#9656)
                            // (#2100 参考对齐: 去 (0.45+0.55·(1-d)) 薄缘亮
                            // 项 — 参考无此; 薄缘亮度由 (1-dt) 首步满额 +
                            // od 亮环自然承担)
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
            // ── #2100 参考直译能量守恒体散射 (clouds.glsl L207-210) ──
            // L += T·radiance·(1-dt): 每步散射=吸收比例(1-dt), **不∝密度d**
            // — 密度只控制 T 衰减 (云缘由 T 累积自然渐变, 云体满额散射)。
            // 旧 ∝d·extK·dt 发射近似: 密度 0.2 → 亮度 0.2×满额 = "淡雾疤"
            // 根源 (风主"和参考有一毛钱关系吗"); 参考 Clouds.png 的白亮
            // 实心云团=本式 + T 快速饱和的联合结果
            float dT = exp(-d * extK * dt);
            Lacc += T * (scatter * thickShade + silver) * (1.0 - dT);
            T *= dT;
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
