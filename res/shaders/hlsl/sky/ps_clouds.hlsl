
// ============================================================================
// ps_clouds.hlsl — 体积云 Raymarch (半/低分辨率通道) + (#2873) 重光照常量打包
//
// (#2873) 输出 RT (RGBA16F) = 「与光源无关的散射基」, 不再烘最终颜色:
//   r = Σw·beers(od)  直射标量基   g = Σw·(1-sF)·ambMul 地面反弹基
//   b = Σw·sF·ambMul  天空环境基   a = 1-T              遮挡度
//   (w=T_prev(1-dT); atmoSun/ambS/atmoGnd/phase/haze 每 texel 恒定 → 提出求和)
// 合成端 ps_sky 用**当帧**太阳状态 + lightPack 小图逐项重光照:
//   C = skyBase*T + [r·atmoSun·phase(rd,L) + g·atmoGnd + b·ambS] (远距雾化同端)
// → 移动太阳时云光影当帧跟上 (旧烘 L → 等整周期 march+crossfade ≈0.6s)。
// lightPack=1 时本 pass 只把四个逐帧 uniform 光照项写入 2×2 RT (march 跳过)。
//
// 算法 (参考直译 clayjohn v2 clouds.glsl + Schneider HZD):
//   - 云层平板 [cloudBase, cloudBase+thickness], 风切变多层 FBM 域扭曲
//   - 覆盖率 remap 塑形 + 高度剖面 (积云圆顶) + 细节侵蚀 (边缘消蚀)
//   - 光照 (#9851 参考直译): 光照三色全取自天空模型采样
//     (直射=气团透射色·sunColor / 环境=45°天空色·2.5混灰 / 地面反弹),
//     向光 March od + 三叶 max HG 相位(原式) + 双 Beer·Powder,
//     能量守恒 L += T·(amb+beersT·sun·phase)·(1-dt)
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

// #2663 云层轨迹交互场 — (#2870 风主令#14435/#14436) 双链分离:
// 生成链 (78aed96 恢复): t8=生成场 (世界XZ 平面交点域, R=生成幅/B=年龄,
//   stamp=层中交点圆盘) + t9=半径记录场 (R=沉积时半径 — 管剖面消费);
// 驱散链 (9dc0 保持): t10=驱散场 (视线域, G=驱散幅/A=年龄, 整条视线清零
//   #14283)。两场各自风平流 (r11.w/r12.w=驱散域补偿, r14=生成域补偿)。
Texture2D trailT : register(t8);      // 生成场 (78aed96 语义)
SamplerState sampTrail : register(s0);   // drawQuadSub s0=LINEAR CLAMP
Texture2D trailRadT : register(t9);   // (#2870) 半径记录场 (米) — 粗细随
                                      // 沉积时滑条, 不随当前滑条/Shift (#2730)
Texture2D trailDisT : register(t10);  // (#2870) 驱散场 (9dc0 视线域)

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
    float4 r11;  // xy=dome块偏移(像素), z=dome尺寸, w=trailOffX(#2804 活场风补偿) (#2100 dome架构)
    float4 r12;  // #2908 x=morph演化 z 轴坐标 morphLive (CPU 逐帧积分
                 //   0.15·evolve/s, 快照冻结 — 周期块/脏块/live重march共用
                 //   同一冻结相位 = 块间一致, 连续性由合成端 crossfade 承担;
                 //   z=morphLive·kMorphZ 见 weatherAt)
                 // #2663 y=brushOn (云层轨迹交互开关: |滑条|>0 且天空激活)
                 // #2663 z=brushK=|滑条| 0-1 (二十二轮: 竖窗厚度∝滑条)
    float4 r13;  // #13762 trail场世界xz AABB (xmin,xmax,zmin,zmax) — brush域剔除
    float4 r14;  // (#2870) 生成场世界域风补偿 xy=off (78aed96 平面交点域)
    float4 r15;  // (#2870) 生成场世界xz AABB — 生成段brush域剔除
    float4 r16;  // (#2873) x=lightPack: 1=本 pass 只把云重光照常量打包写入
                 //   2×2 RT (march/形态采样整段跳过), 0=dome march 块; yzw=保留
};

#define trailAabb r13
#define trailGenOff r14
#define trailGenAabb r15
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
#define trailOffX   r11.w   // #2804 trail活场采样风补偿偏移X (脏块live直写; 冻结快照=0)
#define trailOffY   r12.w   // #2804 trail活场采样风补偿偏移Y (与场风平流/显示端
                            // advection 自洽: 直写内容显示位置=活场当前位置)
#define morphLive     r12.x   // #2908 morph演化 z 轴坐标 (CPU 逐帧积分 0.15·evolve/s,
                              // 快照冻结; z=morphLive·kMorphZ 切 3D 噪声场, 见 weatherAt)
#define brushOn       r12.y   // #2663 云层轨迹交互 (0=跳过采样, 帧级coherent分支)
#define brushK        r12.z   // (#2851 起未用: 竖向窗改族别公式 skTrailRod, 粗细只由
                            //  主场径向剖面承担) — CB 槽保留原布局供诊断回读
#define cflashI       r10.y
#define cflashX       r10.z
#define cflashY       r10.w
#define lightPack     r16.x   // (#2873) 1=重光照常量打包 pass (见 cloudLightTerms)
#define weatherPack   r16.y   // (#3082 W) 1=天气场烘焙 pass (march/形态链整段跳过)
#define weatherQ      r16.z   // (#3082 W) 天气场半幅 (wq 单位=6000m): uv = xz/6000/(2Q)+0.5
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
// (#3082 W) 天气场烘焙纹理 (RG16F: r=cloudType g=wb) — 域 = xz/6000 ∈ [-Q,Q],
// 每快照周期 bake 一次; march 每视步的 ~6次 fbm 改单次采样 (语义同源: weatherCore
// 全部输入来自冻结快照, 特征尺度 6km ≫ texel ~160m = 仅滤波差异)
Texture2D weatherTex : register(t11);

// 屏幕像素 → 图像 UV (与 ripples/sway 同一公式)
float2 pixelToImageUV(float2 px) {
    float2 d = px - imageCenter;
    float2 l = float2(cosSin.x * d.x + cosSin.y * d.y,
                      -cosSin.y * d.x + cosSin.x * d.y);
    return float2(l.x / max(imageDisp.x, 1e-3) + 0.5,
                  l.y / max(imageDisp.y, 1e-3) + 0.5);
}

// ----------------------------------------------------------------------------
// (#2795) 天气图查询 — 从 cloudShape 抽出的纯 p.xz 缓变场 (5km 特征尺度):
// 高度剖面四门限 grad + 覆盖场 wb。抽出动机: lightOpticalDepth 每视步调
// cloudShape 7 次 (6 步+远采样), 每次重算 6×skFbm2 天气链 = march 主成本
// (216 步 × 8 次 × ~500 ops ≈ 每 px 95 万 ALU)。光程 ≤0.5×层厚 (数百 m)
// << 5km 特征尺度 → 光采样点共享视点天气 (Δgrad/Δwb <1%, od 内不可辨);
// 视 march 每步仍精确计算, 天气计算量 8→1/步, 形态逐点公式零改动。
// (#2908 方案A) morph 演化速率标定: morphLive (CPU 逐帧积分 0.15·evolve/s,
// 快照冻结) 乘 kMorphZ 映射为 3D 噪声 z 轴坐标 — z 特征尺度 1 (skFbm3P 一阶
// 八度单元), 形态显著变化周期 T ≈ 1/(0.15·k) = 3.0s@e=1 (k=2.2, 延时摄影
// 目标 2~4s; 旧双场 cos 往返全周期 6.7s)。cloudEvolve 滑条语义不变 (只控
// 速率)。呼吸感联动: crossfade 稀释 ∝ 相邻快照 z 差 Δz = k·0.15·e·快照周期
// (CPU 端 cycMax=0.16/e 令 Δz ≈ 0.053 全档自归一 = 稀释不可辨), k 从 3 起步
// 调 2.2 与周期收紧联动 (Δz 再 ×0.73) — 「云层忽浓忽淡的呼吸感」根除。
static const float kMorphZ = 2.2;

void weatherCore(float2 wq, out float cloudType, out float wb) {
    // 演化 (#9649→#2100→#2589 r2→#2908 方案A): 3D 噪声 z 轴连续推进 —
    // 历史: time 线性平移=剪切无界累积拉斜; 闭环圆周平移(cos/sin, r1)=采样
    // 域平移, e=1 时平移速度>风速 → 云飘向偏离风向且随相位转动 (风主#12266
    // 实测"飘向随机变化", r1 被否根因)。r2 双固定场 morphA/morphB 按
    // morphLive 的 cos 包络交叉淡化 — lerp 往返 = 两形态 6.7s 摆动 (风主
    // "两形态6秒切换"根因), 且 A/B lerp 中间态=两场各半的模糊混合。
    // 方案A: morph 双通道直接取 3D 噪声场在 z=morphLive·k 的切片 — 每相位
    // 点独立新形态, 单向推进永不重复/回头 (延时摄影云海翻涌核心); 相邻快照
    // z 差 ≈ k·0.15·e·周期 ≈ 0.053 (e≥0.18, CPU 端 cycMax=0.16/e 自归一) << 1
    // → crossfade 插值路径 ≈ 真实中间场切片 (无中间形态模糊/呼吸感, e=0 z 冻
    // 结平滑无突变)。零平移纯形态演化 (天气图原地重组, 云团生长消亡, 无位置
    // 分量) 保持 r2 语义。
    // 用 skFbm3P (真 Perlin C², #2100 云专用): skFbm3 的 skHash13 标量
    // normalize=sign() 退化对角平面波 = 海绵状微斑驳源。x/y 双通道沿用旧式
    // xy 偏移去相关 (5.2/9.7), 八度/增益/幅度域与 -0.44 偏移逐项不变
    // (warp 统计保持标定); 4×skFbm2 → 2×skFbm3P 采样成本基本持平。
    float2 morph = float2(skFbm3P(float3(wq * 0.55 + 5.2, morphLive * kMorphZ),
                                  2, 2.5, 0.55),
                          skFbm3P(float3(wq * 0.55 + 9.7, morphLive * kMorphZ),
                                  2, 2.5, 0.55)) - 0.44;
    float2 wdq = (wq + morph * 0.8) * 1.20;
    // 云型场 (#2845 形态族别): cloudType 0=STRATUS 扁层云 / 0.5=STRATOCUMULUS /
    // 1=CUMULUS 高塔。真实云族按**云底高度**分族 (低族可对流发育, 中族成层团块,
    // 高族卷状薄 sheet), 层的**垂直发育幅度**(厚度)只在族内放大剖面 — 旧式云型
    // 只由天气图空间场决定且与厚度无关: 同一层内 stratus 剖面(0.11·thk)与
    // cumulus 剖面(1.0·thk)并存, 厚度拉满时数百 m 薄片与数 km 高塔同屏 =
    // "不同形态云层混乱" (风主#2845)。
    // dev = 厚度发育量 × 高度族别衰减: thk≤400m→0 (纯成层), thk≥3000m→1;
    //       云底 >2200m 起逐入中/高云族, 最多只剩 25% 发育量 (不产生平流层塔)。
    // wN = 天气场归一 (skFbm2 面积实测 μ0.425 σ0.119 → 归一到 0..1, μ=0.5),
    //      只在族别区间内做空间扰动 → 同一层形态族别一致、团块仍有疏密差异。
    float wType = skFbm2(wdq + 3.3, 2, 2.5, 0.55);
    float wN = saturate((wType - 0.20) * 2.2);
    float dev = saturate((cloudThick - 400.0) / 2600.0)
              * (1.0 - 0.75 * smoothstep(2200.0, 4000.0, cloudBase));
    cloudType = lerp(0.18 + 0.30 * wN, 0.62 + 0.38 * wN, dev);
    // 覆盖场 — #2845 饼干化根修: 参考 weather.bmp B 通道实测 μ0.577 σ0.174
    // ∈[0.07,1] **平滑连续** (特征 ~2km)。旧式 saturate((v-0.30)*4) 把同一 fbm
    // 二值化: 成片 wb=0 (全空) / wb=1 (均质) → 天气单元内 base·g 全域越过门限
    // = 满幅均质雾块, 竖向轮廓只剩等高度 g 斜坡 → 平顶平底圆盘 (风主#2845 红圈)。
    // 改为 σ对齐线性映射 (参考同分布)。
    // (#15862) wb **只作空间团簇场**，不再被 coverage 抬平 (旧 cov²→wb=1 把滑条
    // 混进形态场，与门限耦合导致覆盖率非线性饱和) — 「覆盖率 = 云层覆盖天空的
    // 面积分数」改由消费端 cloudShape 按 wb 分位门限换算 (见 covAreaMask)。
    wb = saturate(0.577 + (skFbm2(wdq + 77.7, 2, 2.5, 0.55) - 0.425) * 1.462);
}

// (#3082 W) 云族剖面 — 原 weatherAt 内联式逐分量不变 (烘焙端只存 cloudType,
// 消费端按同式重建 grad: 剖面是 cloudType 的纯函数, 零语义差)
float4 skGradFromCloudType(float cloudType) {
    float wS = 1.0 - saturate(cloudType * 2.0);
    float wSC = saturate(1.0 - abs(cloudType - 0.5) * 2.0);
    float wC = saturate(cloudType - 0.5) * 2.0;
    return float4(0.02, 0.05, 0.09, 0.11) * wS
         + float4(0.02, 0.20, 0.48, 0.625) * wSC
         + float4(0.01, 0.0625, 0.78, 1.0) * wC;
}

// (#3082 W) 每视步天气查询 — 纹理命中 (烘焙域 = xz/6000, 风时刻偏移已在 bake 端
// 折入 → 消费端无 windVec·time 大数相减, float32 精度安全)。
// weatherQ<=0 (纹理未建/bake 未跑) → 逐位回退原解析式。
void weatherAt(float2 xz, out float4 grad, out float wb) {
    if (weatherPack < 0.5 && weatherQ > 0.0) {
        float2 uv = (xz * (1.0 / 6000.0)) * (1.0 / (2.0 * weatherQ)) + 0.5;
        float2 wv = weatherTex.SampleLevel(sampTrail, uv, 0).rg;   // s0=LINEAR CLAMP
        grad = skGradFromCloudType(wv.x);
        wb = wv.y;
        return;
    }
    float ct;
    weatherCore((xz - windVec * time) / 6000.0, ct, wb);
    grad = skGradFromCloudType(ct);
}

// ----------------------------------------------------------------------------
// (#2873) 生成云 = 笔迹只注入「范围 + 一半密度」, 形态/侵蚀/光影全走原生云链。
// 范围 = 方向域笔迹锥 ∩ 「云层中面上的球链」(轨迹扫掠成圆棍):
//   球心 = 本视线与云底中面交点 (世界面恒定 → 任何仰角同一条中面, 无仰角相关的
//   深度断层), 超出本视线可见云段时钳回段内 (连续, 不产生水平缝 #14596);
//   世界半径 rW = 斜距·tanδ (笔刷角半径, CB r14.z) 并设下限 kTrailRodMinM —
//   「屏幕足迹恒=笔刷」使沿视线弦长随仰角从数十 m 到公里级剧变, 无下限时掠射
//   τ≈9~90 饱和(过密实 #14589/#14590)、天顶 τ≈0.01(看不见), density/detail
//   滑条全程失效; 取弦长恒 ~1km 后 τ = σ·d·2rW 只随 density 与噪声场变化。
static const float kTrailDensityFrac = 0.50;   // 生成云密度 = 原生一半 (风主设计原则 #3128, 经 densK 消光系数施加)
static const float kTrailCovFloor = 0.24;      // 笔迹区形态筛阈值下限 (与覆盖滑条取较大值，恒定不随
                                                // 天气场 wb 调制; 取窄值让噪声等值面主导轮廓 → 团簇
                                                // 絮缘而非笔刷形状的平滑白毯, 侵蚀才咬得动 #14590)
static const float kTrailAmpFloor = 0.12;      // 笔迹区幅度下限 (cov≈0 处仍能生成 #14534/#14596;
                                                // 上限恒 ≤ 原生云峰值标度 → densK=0.5 = 原生一半 #3128)
static const float kTrailRodMinM = 500.0;      // 圆棍世界半径下限 (抑仰角相关的形态剧变)
static const float kTrailRodMaxM = 2000.0;     // 上限 (抑大笔刷掠射长弦光学饱和;
                                               // 实测更大半径会让向光光程随单体变粗而压暗)
// 消光口径 — 「原生一半」= densK 消光系数分数 (kTrailDensityFrac)，σ 不再按参照光程
// 折算放大：旧 kTrailTauRefM 折算把 σ 放大 4500/(2rW) ≈2.25~4.5×，稀疏天空下生成云因此
// 比原生云更浓 (#3128)。圆棍弦长 ≥2·kTrailRodMinM = 1km，短弦无需补偿 (density 滑条仍单调)。

// (#3082 T) 视线级 trail 常量预计算 — skTrailRayC 对 p 缩放不变 (方向域恒定),
// 圆棍几何只依赖 (rdY, t0, t1) → 整条视线一次算好, march 每步直接取用。
// 旧实现每视步重做 skTrailRayC + 双 AABB smoothstep + 场采样 + trailRodGeo
// (216 步 × 同值 = 纯冗余, 且每步一次纹理 fetch)。
struct TrailRay { float4 tr; float dC; float rW; float yC; };

// 方向域笔迹场查询 (生成 R / 驱散 G / 年龄 B/A) — march 与 main 步进门控共用,
// domW(AABB 距离域羽化 #2863) 与场域边缘衰减一并乘入, 避免两处口径漂移。
float4 trailField(float3 dir) {
    float2 cRay = skTrailRayC(dir);
    float2 domLo = float2(trailAabb.x, trailAabb.z);
    float2 domHi = float2(trailAabb.y, trailAabb.w);
    float2 tD = (cRay - domLo) / (domHi - domLo + 1e-9);
    float2 eD = smoothstep(0.0, 0.03, tD) * (1.0 - smoothstep(0.97, 1.0, tD));
    float domW = eD.x * eD.y;
    if (domW <= 0.001) return float4(0.0, 0.0, 0.0, 0.0);
    float2 tuvD = (cRay + float2(trailOffX, trailOffY) + 40960.0) * (1.0 / 81920.0);
    float2 efD = smoothstep(0.0, 0.03, tuvD) * (1.0 - smoothstep(0.97, 1.0, tuvD));
    return trailDisT.SampleLevel(sampTrail, tuvD, 0) * (efD.x * efD.y) * domW;
}

// 本视线的生成圆棍几何 — 与 cloudShape/main 同式 (单一真值)。
// out: dC = 球心斜距 (<0 = 无可见云段), rW = 世界半径, yC = 球心高度。
void trailRodGeo(float rdY, float t0, float t1, out float dC, out float rW, out float yC) {
    dC = -1.0; rW = 8.0; yC = cloudBase;
    float halfSpan = 0.5 * (t1 - t0);
    if (halfSpan <= 0.0) return;
    float midSlant = (cloudBase + cloudThick * 0.5) / max(rdY, 1e-4f);   // 中面交点斜距
    rW = clamp(0.5 * (t0 + t1) * trailGenOff.z, kTrailRodMinM,
               min(kTrailRodMaxM, cloudThick * 0.6));
    dC = (halfSpan <= 2.0 * rW) ? 0.5 * (t0 + t1)
                                : clamp(midSlant, t0 + rW, t1 - rW);
    yC = dC * rdY;
}

// (#15862) 覆盖率 = 云层覆盖天空的**面积分数** — 天气团簇场 wb 决定「哪些区域有
// 云」。滑条 cov 取 wb 的**经验分位门限** t = Q(1-cov)：cov=0 → t≈场最大值 (晴空)
// / cov=0.5 → t=中位数 (恰半空被云) / cov=1 → t≈场最小值 (阴天满铺)。
// Q 由 CPU 标定 (600k 样本复现 skFbm2 octaves=2/gain=0.55 → wb 分布 μ0.380 σ0.211,
// 六阶最小二乘拟合, 映射误差 <1.5%)。旧式 wc=cov·wb 直接作 remap 门限 1-wc，而
// base·g 分布均值≈0.88 → cov=0.3 已大面积越阈 (基本满铺)、0.5 起整幅被云吞没
// (风主令#15862)；高斯 Φ⁻¹ 假设亦错 (fbm 值噪声分布偏斜，median 0.358/q0.9=0.678)。
static const float kCovEdge = 0.04;    // 团簇边缘柔化宽度 (wb 域 — 渐隐边界: 部分
                                       // 掩码→部分alpha; 过宽时低cov尾巴被低仰角
                                       // 视程累积放大 = 低段覆盖地板, 实测 0.04 平衡)
static const float kShapeCov = 0.30;   // 云团内部形态筛阈值 (噪声等值面 → 絮缘)
static const float kShapeAmp = 0.35;   // 云幅度峰值标度 (浓淡只由 density 承担)

// wb 分位函数 Q(p) — p^0..p^6 Horner (主体段 p≤0.9 误差 <0.01; Q(1) 实算
// =0.9615 ≠ 设计值 1.0 → 尾段不可用, 见 covAreaMask 尾部表)
float wbQuantile(float p) {
    p = saturate(p);
    return 0.0142903 + p * (0.8049629 + p * (3.0251087 + p * (-22.8157327
        + p * (56.8478488 + p * (-60.3352012 + p * 23.4192462)))));
}

// (#15862) wb 上尾精确分位表 (CPU 200万样本复现 skFbm2(oct 2/lac 2.5/gain
// 0.55)+seed 77.7 → wb=saturate(0.577+(v-0.425)·1.462), 上尾 P(wb≥t)=cov)。
// 尾段 (cov≤0.10) 六阶多项式误差 ±0.03 且 Q(1)=0.9615: cov→0 门限失守 →
// P(wb>0.96)≈1% 的团簇恒有云 = cov=0 仍 9.3% 晴空地板 (实测) 的根因。
// 表首段按分位精确加密 (0.0005/0.001 节点): wb 分布在 t∈[0.98,1.0] 呈对数
// 衰减, 线性摆幅无法表达。t(0)=1.0+kCovEdge 越过平顶 (P(wb=1)=0.044%) +
// edge 下限 = 硬晴空; cov<0.0005 时 t≥0.997 平顶仍全部供给 (P 恒 0.044%
// 以下, 视觉 <3%)。
static const float kQTxCov[10] = { 0.0, 0.0005, 0.001, 0.002, 0.004, 0.008, 0.015, 0.03, 0.05, 0.10 };
static const float kQTtThr[10] = { 1.0 + kCovEdge, 0.9968, 0.9807, 0.9572, 0.9262,
                                   0.8909, 0.8537, 0.7978, 0.7526, 0.6785 };

// (#15862) 滑条 cov → covMap (march 掩码概率域) 的实测逆映射 — 21 点等距
// LUT (fine.py 全档实测管线响应 T 的逆函数; 见 main covMapLookup 调用点注释)
static const float kCovLutM[21] = { 0.0000, 0.0057, 0.0118, 0.0261, 0.0421,
                                    0.0652, 0.0918, 0.1284, 0.1742, 0.2222,
                                    0.2795, 0.3371, 0.4123, 0.4905, 0.5540,
                                    0.5967, 0.6294, 0.6590, 0.6941, 0.7317,
                                    1.0000 };
float covMapLookup(float cov) {
    cov = saturate(cov);
    float f = cov * 20.0;
    int i = (int)floor(f);
    i = min(i, 19);
    return lerp(kCovLutM[i], kCovLutM[i + 1], saturate(f - (float)i));
}

// wb 团簇场 → 面积掩码 (1 = 该处天空被云覆盖)
// (#15862) cov≤0.1 尾部表插值 / cov>0.1 多项式; edge 下限 1e-3 = 除零防御
// (cov=0 时 edge·cov 收缩到 0 → smoothstep(e,e,x) 的 NaN→saturate(NaN)=1
// D3D 规则放行饱和值 = 又一条晴空泄漏路径)。
float covAreaMask(float cov, float wb) {
    cov = saturate(cov);
    float t;
    if (cov < 0.1) {
        int i = 0;
        [unroll] for (int k = 0; k < 9; k++)
            if (cov >= kQTxCov[k + 1]) i = k + 1;
        float x0 = kQTxCov[i], x1 = kQTxCov[min(i + 1, 9)];
        float fr = saturate((cov - x0) / max(x1 - x0, 1e-6));
        t = lerp(kQTtThr[i], kQTtThr[min(i + 1, 9)], fr);
    } else {
        t = wbQuantile(1.0 - cov);
    }
    float edge = max(kCovEdge * saturate(cov * 3.0), 1e-3);
    return smoothstep(t - edge, t + edge, wb);
}

// 云密度场 — #2100 参考直译 (clayjohn v2 clouds.glsl density() L109-137):
// 基础形状自侵蚀 → 云型高度梯度 → 面积掩码 (覆盖率) + 形态筛阈值 → 小尺度侵蚀
// + 高度反转 → 高度 pow。(#15862) 覆盖率只决定「哪些区域有云」(covAreaMask)，
// 幅度/浓淡由 density 滑条承担; density = 消光标度 (extK 链, 风主认可光影版语义)
// lod = 基础域 mip 级 (采样核随步距/散布选级); detail 域 (qd=q·3.0 = 2km
// 标度, #2891 粒度×2) mip 偏移 +0.267, 两域采样核世界尺度一致。
// (#2795) grad/wb = 调用方传入的天气图 (视点查询值, 光 od 共享复用)
// band = 笔迹占据度 (0=无笔迹)
// covEff = (#15862) 滑条经实测标定映射后的掩码门限分位 (见 main covMap 多项式)
float cloudShape(float3 p, float lod, float dy, out float band,
                 const TrailRay trRay, float4 grad, float wb, float covEff) {
    float hf = saturate((p.y - cloudBase) / max(cloudThick, 1.0));
    float hb = 0.0;   // 笔迹圆棍本体高度分数 (管底→管顶; 天然像素不参与)

    // 风偏移: 采样域取 -wind → 云团沿 +windVec 漂移 (与雨/浪同向)。
    // #2100 风速标度统一: march ×1.0 = 合成端 advection ×1.0 (零跳变)
    float3 q = p - float3(windVec.x, 0.0, windVec.y) * time;
    q *= 1.0 / 6000.0;
    // 3D 纹理域: 128³ = 12.5km (q 单位 6km → ×0.48 = 1 周期/12.5km)
    float3 nq = q * 0.48;

    float g = smoothstep(grad.x, grad.y, hf) - smoothstep(grad.z, grad.w, hf);

    // ── 云交互 (t10 方向域单场: R=生成幅 G=驱散幅 B/A=年龄, 规则见 skTrailRefH) ──
    // 生成 = **有限体积圆棍**: 球心 = 本视线与云层体积中面交点 (屏幕投影恒 = 鼠标点),
    // 世界半径 = 交点斜距 × tanδ (CB r14.z, 生成 stamp 锁存 → Shift/驱散不改已生成
    // 材质 #2730) → 角半径与笔刷圆盘一致 (屏幕足迹任何仰角恒等粗), 而沿视线弦长
    // ≈2rW (数百 m) ⇒ τ 落在可响应区间 (density/detailAmp 滑条有效 #14590)。
    // 旧两种形态各错一半: 方向域贯穿柱 (掠射穿 30+km → 密实白条、滑条饱和) /
    // 世界XZ沉积圆盘×竖向窗 (掠射视路串起一串远盘 → 下半天空帘幕 #14592)。
    float bandMask = 0.0;
    float trHole = 0.0;
    if (brushOn > 0.5 && p.y > 1.0) {
        float lp = length(p);
        float4 tr = trRay.tr;              // (#3082 T) 视线级常量 (原每视步 trailField(p))
        trHole = tr.g;
        if (tr.r > 0.0 || tr.g > 0.0) {
            float dC = trRay.dC, rW = trRay.rW, yC = trRay.yC;   // (#3082 T) 视线级常量
            if (dC > 0.0) {
                // 球截面归一距离: 角向 (笔刷核剖面) + 竖向 + 沿视线三分量 L2
                float rhoH = 1.0 - min(1.0, tr.r);
                float rhoV = abs(p.y - yC) / rW;
                float rhoD = abs(lp - dC) / rW;
                bandMask = 1.0 - smoothstep(0.45, 1.0,
                             sqrt(rhoH * rhoH + rhoV * rhoV + rhoD * rhoD));
                // (#13769) trail 场覆盖格子呈块状 → 3D噪声调制打散 (冻结于结构域 q,
                // 与带体同步演化不闪烁)
                float bmN = cloudNoiseT.SampleLevel(sampCN, nq * 2.9 + 31.0, lod).b;
                bandMask *= saturate(0.7 + 0.55 * bmN);
                // detail 侵蚀/浓淡分数 = **沿视线穿过本圆棍体的归一高度分数** (球底→球顶,
                // (p.y-yC)/(rW·rdY) ≡ (lp-dC)/rW)。旧式除以世界竖向跨度 2rW: 掠射/中仰角
                // 的弦只穿过球体中部薄层 → hb≈0.5·rdY 近常数 → eGain 与 detailAmp 几乎
                // 无关 (风主令#14590「细节侵蚀对生成云作用微弱」根因)。现按真实穿体路径
                // 取满量程 → 底密顶絮与侵蚀随 detailAmp 全程咬合; 天然像素 band=0 用 hf。
                hb = saturate(0.5 + 0.5 * (lp - dC) / max(rW, 1.0));
                // (#14283) 驱散削生成材质; (#13326) 年龄序: 只削比空洞更旧的带体
                bandMask *= 1.0 - tr.g * saturate(tr.b - tr.a);
            }
        }
    }
    band = bandMask;
    // 早退: 天然云型无占据且此处无笔迹足迹 → 不采基础纹理 (晴空零成本)
    if (g <= 0.0 && bandMask <= 0.0) return 0.0;

    // 基础形状 + 自侵蚀 (#2100 3D 纹理): R=PW 形状, GBA=worley fbm 侵蚀
    // (参考 L117-122: fbm=g·0.625+b·0.25+a·0.125; base=remap(R, -(1-fbm),1))
    // #2589 r2: 结构域采样坐标固定 — 旧闭环圆周平移(半径0.5×12.5km域=
    // 6.25km平移)是云轮廓主体位移: e=1时平移速度0.98km/s>风速0.75 → 飘向
    // 偏离风向且随相位转动 (风主#12266"飘向随机变化"主源), 快照冻结下
    // 147m/周期位置跳变=放大时阶梯感主源。云团大形态静止(只随wind平移=
    // 飘向恒=风向), 演化由morph域(weather图重组)承担
    float4 nT = cloudNoiseT.SampleLevel(sampCN, nq, lod);
    float n = nT.r;
    float e = nT.g * 0.625 + nT.b * 0.25 + nT.a * 0.125;
    float base = skRemap(n, -(1.0 - e), 1.0, 0.0, 1.0);

    // ── coverage — (#15862) 面积语义：覆盖率决定「哪些天空区域有云」(wb 分位门限
    // covAreaMask)，云团内部形态筛阈值与幅度标度和覆盖率**解耦** (浓淡由 density
    // 滑条承担)。空洞 G 削减天然云 = 驱散穿透云层语义；笔迹按占据度注入等效覆盖
    // (见 wc/amp 行) → cov=0 也能生成 (#14534)，门限与中等覆盖率天然云同级 →
    // 同一噪声等值面筛出团簇絮缘 (#14589)。幅度封顶 kShapeAmp 与天然同标度，
    // 「一半」只经 densK (#3128)。
    float areaMask = covAreaMask(saturate(covEff), wb) * (1.0 - trHole);
    // 笔迹区**解耦**两个量（都取全天空恒定的覆盖滑条，不乘天气场 wb 纹理 → 沿笔迹连续，
    // 风主令#15860「屏幕空间纹理控制生成云密度」根因）：
    //   形态筛阈值 wcGen = max(coverage, kTrailCovFloor) — 宽松恒定，保证噪声等值面筛出
    //     团簇絮缘（cov 低处若直接用滑条值 → 门限≈0.84 筛不出材质 = 「画不出云」）；
    //   幅度上限 ampGen = min(max(coverage, kTrailAmpFloor), kShapeAmp) — 恒 ≤ 原生云峰值
    //     标度，配合 densK=0.5 消光系数即「生成云密度 = 原生一半」(#3128)。
    float wcGen = max(saturate(coverage), kTrailCovFloor);
    float ampGen = min(max(saturate(coverage), kTrailAmpFloor), kShapeAmp);
    // (#15864 风主令·形态根修) 面积掩码不再硬乘 base (smoothstep 刀切圈定 = 馒头块
    // +方块碎片, 风主令#15864「简单大块柱状」根源) — 改为**乘入形态筛门限 wc**:
    // 掩码高 (团簇核) → wc 高 = 门限低 = 厚实; 掩码低 (团簇外/边缘) → wc 低 = 门限
    // 高 = 噪声等值面被削成薄絮残片 → 自然絮缘渐隐 (旧式 wc=cov·wb 空间起伏语义
    // 回归)。幅度同步随掩码渐弱 (0.35 系数)。wbShape 起伏保留 (团簇内浓淡层次)。
    float wbShape = saturate(wb * 2.4);                           // wb μ0.38 → μ0.91
    float wcNat = saturate(kShapeCov * lerp(0.9, 1.9, wbShape) * areaMask);
    float ampNat = saturate(kShapeAmp * lerp(0.35, 1.7, wbShape) * lerp(0.35, 1.0, areaMask));
    float wc = lerp(wcNat, wcGen, saturate(bandMask));
    float gEff = max(g, bandMask);
    base = skRemap(base * gEff, 1.0 - wc, 1.0, 0.0, 1.0);
    base *= lerp(ampNat, ampGen, saturate(bandMask));

    // ── detail 侵蚀 — 参考直译 (clouds.glsl L132 small_scale: p*0.001 = 1km
    // 重复域, 纹素 ≈15.6m; R通道 PW 花椰菜入 hfbm = r·0.625+g·0.25+b·0.125) ──
    // 旧域 q*1.8 (3.33km 重复) 比参考粗 3.3× → 侵蚀褶是数百 m 尺度的大褶,
    // 在掠射长视路上读作嵌套贝壳层纹 (云厚↑采样核随之放大、密度↑消光对比
    // 放大 → 越厚越浓越明显)。#2891 风主令: 细节太细碎 → 采样粒度放大一倍,
    // q*3.0 = p/2000m (参考 small_scale 1km 标度的 2×)。
    float3 qd = q * 3.0;
    // 上升流世界速度不变 (1.15 m/s), 换算到 2km 域
    qd.y -= time * 1.15 / 2000.0;
    // #2589 r2: detail域采样坐标固定 — 形态演化由 morph 域统一承担 (#2908:
    // morph 域=3D 噪声 z 轴连续推进, 见 weatherAt; detail 域仍固定不另演化)
    // #2845 mip 余量按各域纹素分别取: 基础域保持 ×2.6 (#2842 齿纹修复不变),
    // detail 域纹素 = 2000/128 = 15.6m (#2891 域×2 ⇒ mip 偏移同步 -1 级:
    // 0.267 = 旧 1.267 - log2(2), 有效滤波核世界尺度与旧 1km 域逐位一致)。
    float dlod = max(lod + 0.267, 0.0);
    float4 dT = cloudNoiseT.SampleLevel(sampCN, qd, dlod);
    float det = dT.r * 0.625 + dT.g * 0.25 + dT.b * 0.125;
    // #2100 detFade 0.4地板+40km衰减: 旧 1-len/25000 使可见地平带(10-30km)
    // 细节侵蚀≈0 = 光滑透镜blob; 16F纹理+dome1152²下保留40%细节不闪
    // (步距抗混叠已由 mip 预滤波承担, 此处只保留幅度距离衰减)
    float detFade = max(0.4, saturate(1.0 - length(p) / 40000.0));
    // 侵蚀强度与高度 pow = 原生云链原式 (参考 hfbm·0.4·h; detailAmp滑条 0.75~1.75
    // 增益带, 风主观值0.09 → ×0.84 ≈ 参考强度)。高度因子 = 天然层内分数 hf, 笔迹处按
    // 占据度混入**圆棍本体分数** hb: 天然像素 hb=0 逐位不变; 笔迹若吃整层 hf
    // (≈rW/cloudThick≈0.1) 则侵蚀与浓淡完全不随 detailAmp/density 变化 (#14590)。
    float hEff = lerp(hf, hb, saturate(bandMask));
    // 侵蚀强度与天然云链**同式** (#3128)：旧按占据度 ×(1+1.6·bandMask) 加强 → 笔迹区
    // 侵蚀阈值 det·eGain 远超幅度标度 → 生成云被蚀穿、大片地方画不出云 (风主令#15860)。
    // detailAmp 滑条对生成云仍明显有效（hEff=圆棍沿视线穿体满量程分数）。
    float eGain = 0.4 * detFade * hEff * lerp(0.75, 1.75, saturate(detailAmp));
    det = lerp(det, 1.0 - det, saturate(hEff * 4.0));
    base = skRemap(base, det * eGain, 1.0, 0.0, 1.0);
    return pow(saturate(base), (1.0 - hEff) * 0.8 + 0.5);
}

// 采样过滤 mip 基准 — 基础噪声纹素世界尺寸 (12.5km / 128 = 97.66m)。
// skLodFor(d): 以间距/散布 d 为等效采样核选预滤波级。余量取 ×2.6 —
// 盒滤波 (硬件三线性≈box) 通带边界≈核宽, sinc 旁瓣在 1.5×核宽处仍有 ~20%
// 幅度; 步距 S 只有当核 ≥2.6S 时旁瓣成分才满足 Nyquist (周期 ≥2S)。旧 ×1.4
// 余量下掠射长视路 (S≈100-190m) 残留 detail 旁瓣被高消光对比放大 = 齿纹。
// cloudShape 内 detail 域按域标度自动偏移 (2km 域 ⇒ +0.267)。视/光 march
// 共用同一规则。
static const float kNoiseTexelM = 12500.0 / 128.0;
float skLodFor(float d) { return max(0.0, log2(d * 2.6 / kNoiseTexelM)); }

// (#2873 风主令#14446) 光学厚层扩散照明幅度标定 (两流近似相对量):
// 直射份额 kMsSun×atmoSun×相位 / 环境份额 kMsAmb×(天空环境|地照)
static const float kMsSun = 0.08;   // 扩散直射份额 (薄云=0, 厚云饱和)
static const float kMsAmb = 0.75;   // 漫射逃逸份额 (ω≈0.997 厚层不被吸收, 层底中灰)

// 向光光学深度 (Beer 定律输入)
// #9750 十五轮D 立体感根修 (clayjohn v2 clouds.glsl 同构): 旧 ls=层厚·0.28
// → 6 步总程 1.68×层厚, 采样全部穿出云层的空白/远云区 → 层内所有点的 od
// 近似同值 (实测 od·σ≈3.3 均匀) → beers 链饱和 → 光照只剩均匀环境项 =
// "白天 6~18 点云只会整体亮度变化、无光影立体感"根因。
// 现 ls=层厚·0.09 (6 步=0.54×层厚, 全部在层内) → od 随采样路径在层内的
// 位置真实变化 (顶部薄/底部厚) = 顶亮底暗的空间梯度; 远采样 8×ls 承担
// 大尺度云柱自阴影 (低频明暗分异)。采样次数不变 = 性能零变化。
// (#2795) grad/wb=视点天气图传入共享 (光程数百 m << 5km 天气特征尺度)
// (#2873⑦ 风主令#14590/#14592) baseY/thk = **该样本所处云体的几何尺度**: 天然像素 =
// (cloudBase, cloudThick) 逐位不变; 笔迹像素按占据度换成圆棍自身厚度 (2rW)。旧式让
// 孤立小球吃整层平板几何光程 (geoPath→8·thick≈45km) → od 数十~数百 → beersT≈0 →
// 提高云密度反而把生成云压成黑块 = 「密度滑条对生成云毫无作用/光影混乱」根因。
float lightOpticalDepth(float3 p, float3 L, float4 grad, float wb, float densK,
                        float minLod, float baseY, float thk, const TrailRay trRay,
                        float covEff) {
    static const float3 kRV[6] = {
        float3(0.0, 0.0, 0.0),
        float3(-0.506, -0.036, -0.862), float3(-0.325, -0.946, 0.014),
        float3(0.090, -0.274, 0.958),   float3(0.281, 0.424, -0.861),
        float3(-0.169, 0.147, 0.975) };
    // 平板几何光程 — hRem/|L.y| = p→层顶(顺光)/层底(逆光) 的层内剩余路程:
    // 云顶 ≈0 (受照最亮), 层底 = 厚/|L.y| (背光最暗) ⇒ 阴影正确落在云层**下方**
    // (旧固定 ls=thk/64 与高度无关 → 云顶也积累满程 = 「暗部出现在云层上方」)。
    float hRem = (L.y > 0.0) ? (baseY + thk - p.y) : (p.y - baseY);
    float geoPath = min(max(hRem, 0.0) / max(abs(L.y), 1e-3f), thk * 8.0);
    // 采样限程 — 低日掠射 geoPath 可达 8×层厚, 按全程步距密度采样会漂到数 km
    // 外的其他云团 = 「阴影偏离到云层外面」(风主令#14501)。现密度只在本点附近
    // ≤1.5×层厚内采样, 光程量级用 局部平均密度 × geoPath 还原 (平板假设:
    // 本云柱的密度沿光路近似延续)。
    float samplePath = min(geoPath, thk * 1.5);
    float ls = max(samplePath / 24.0, 3.0);
    float cd = 0.0;
    float3 sp = p;
    float odBand = 0.0;   // cloudShape out (光od不需笔迹占据度)
    [loop] for (int i = 0; i < 6; i++) {
        if (i >= (int)lightSteps) break;
        sp += L * ls + kRV[i] * ls * (float)i;   // 锥形扩散 (参考同式)
        // 预滤波下限 = 视步核 (minLod): od 的空间频率必须低于视采样 dt, 否则
        // 暗部高频欠采样逐 texel 抖动 = 「颗粒感严重」(风主令④)
        cd += cloudShape(sp, max(skLodFor(ls * (1.0 + (float)i)), minLod),
                         L.y * ls, odBand, trRay, grad, wb, covEff);
    }
    // 远采样 (参考 L195: 低频大尺度云柱自阴影, 密度 pow 高度衰减) — 同受限程约束
    float3 dp = p + L * min(ls * 18.0, samplePath);
    float dhf = saturate((dp.y - baseY) / max(thk, 1.0));
    float cdFar = pow(cloudShape(dp, max(skLodFor(ls * 18.0), minLod),
                                 L.y * ls * 18.0, odBand, trRay, grad, wb, covEff),
                      (1.0 - dhf) * 0.8 + 0.5);
    // (#2900) rhoAvg 与 lightSteps 解耦 — 远采样项固定权重 1/2 (=爆刷 2 步
    // 语义)。旧式 (Σd+dFar)/N 使向光 od 随步数漂移: 爆刷 2 步 rhoAvg≈1.5ρ vs
    // 满质 Mid 3 步 1.33ρ / High 6 步 1.17ρ (锥形扩散第 3+ 步横向数百 m 在
    // 碎积云区系统性出云柱 d3≈0 → od 差可达 ~33%) → 拖太阳时爆刷版暗部强,
    // 松手后 crossfade 揭示满质周期版整幅变亮 = 「云层阴影暗部逐渐变亮,
    // 立体感微弱」根因。CPU 端 (#2900) lightSteps 已恒 2 (爆刷与满质共用
    // 同一采样集) → cd/2+dFar/2 ≡ (cd+dFar)/2 逐位等价爆刷版, 两版零漂移。
    // σ 与视消光同源 (density·0.023·densGain·d), ρ̄ = 循环步均值 + 远采样项:
    // od = σ·ρ̄·geoPath (旧 cd·ls 只计采样步距, 低估真实光程 ~3.4×)
    float rhoAvg = saturate(cd / max(lightSteps, 1.0) + cdFar * 0.5);
    return density * densK * 0.023 * lerp(1.0, 4.0, smoothstep(0.5, 1.0, density))
         * rhoAvg * geoPath;
}

// HG 相位原式已迁 sky_common.skHGCloud (#2873) — march 与合成端重光照同源

// ----------------------------------------------------------------------------
// (#2873) 云重光照常量打包 — 「光源无关的散射基 + 当帧光源」分离的根
//
// dome 不再烘焙最终颜色 L: 只存与太阳方向**无关**的累积分量 (见 main 累积链),
// 直射色/相位/环境色/远距雾化全部移到 ps_sky 合成端逐像素用**实时**太阳状态
// 计算。旧式光照烘进 dome 纹理, 太阳变更必须等整周期分块 march + crossfade
// (~0.6s) 才显现 = 风主#14446「移动太阳位置, 对应位置云层过600ms才被照亮」。
//
// 本 pass (lightPack=1, 2×2 RT) 把四个逐帧 uniform 光照项写入纹理小图
// (pos(x,y): y=行 / x=列; 消费端按 uv=(列,行) 采样):
//   pos(0,0)=(atmoSun.rgb, amb.r)  pos(1,0)=(amb.g, amb.b, gnd.r, gnd.g)
//   pos(0,1)=(gnd.b, haze.rgb)      pos(1,1)=(gloom, sunTrans, 0,0)  (#2873①a/N1)
// 消费端见 ps_sky.hlsl 体积云合成。⚠️ 与 skSkyRadiance/skSunTransmit/
// skHorizonColor (天空背景同源) 及 ps_sky 消费式必须逐项一致。
struct CloudLight { float3 sun; float3 amb; float3 gnd; float3 haze; float gloom; float sunTrans; };

// (#2873 风主令#14446①) 光源方位侧采样方向 — 环境/地照旧取**固定方位**
// ((0.7071,±0.7071,0), 即世界 +X 侧) = 与太阳/月亮方位无关 → 云的明暗分布随
// 太阳移动不变 = 「云层大部分明暗成分为固定位置的伪造阴影」。现取光源
// (白天=太阳 / 夜间=月亮) 方位平面内给定仰角的单位方向。
float3 lightAzUnit(float3 L) {
    float3 h = float3(L.x, 0.0, L.z);
    return h / max(length(h), 1e-4f);
}
float3 dirAtElev(float3 lAz, float sinElev) {
    float c = sqrt(max(1.0 - sinElev * sinElev, 0.0));
    return normalize(lAz * c + float3(0.0, sinElev, 0.0));
}

// (#2873 风主令#14506①) 太阳是否位于**层底下方** — 层底视仰角 tanB =
// cloudBase/(0.35·farM) (典型可见距离处层底的仰角)。太阳低于它 ⇒ 阳光不被本层
// 遮挡, 层下半球仍有直射与地平辉带 (黄昏满铺云: 天空正常橙色/云底受照, 场景不得
// 压全黑); 太阳高于它 ⇒ 层下半球只剩缝隙透入与地面反照 (正午满铺: 天空几乎全黑)。
// 旧 altOpen 只看云底高度 (alt>0 即全开) → alt=1675 高日满铺云仍读亮蓝 ✗。
float sunBelowLayer() {
    // max(...,1) 防 farKm=0 (打包 pass 若未填层几何) 时 0/0 → NaN 污染 gloom/光照
    float tanB = cloudBase / max(farKm * 1000.0 * 0.35, 1.0);
    return 1.0 - smoothstep(tanB, tanB + 0.25, sunDir.y);
}

// (#2873 风主令#14506①a / #15862 重定) 层整体遮蔽系数 — 太阳位于层**上方**时，到达层底
// 以下的通量 = 层的面积平均**向下通量** = 缝隙全透 (1-coverage) + 覆盖区「层顶受照经
// 多次散射向下逃逸」份额 D(τ) = 0.5+0.5·exp(-τ)。云滴单次散射反照率 ω≈0.99 保守散射：
// 光不被吸收而是散射，厚层终将从层底逃逸 (两流: 入射通量约一半向下) → 满铺厚云读作
// **亮灰阴天** (现实阴天天空比蓝天更亮)，而非旧式把单散射透射 T̄(τ=98 → 0.06) 当作层下
// 照明导致「满铺塌成黑幕」。τ 小 (薄云) → D→1 透出不压暗。
// 太阳在层**下方** (黄昏) → gloom=1，地平辉带照常照亮云底与层下天空。
float cloudGloom() {
    float densGain = lerp(1.0, 4.0, smoothstep(0.5, 1.0, density));
    float tau = density * 0.023 * densGain * 0.35 * cloudThick;
    float down = 0.5 + 0.5 * exp(-tau);
    float esc = lerp(1.0, down, saturate(coverage));
    return lerp(1.0, esc, 1.0 - sunBelowLayer());
}

// (#2873 风主令#14446 N1) 直射穿层透射 — 日盘/前向散射峰/云隙光的光必须沿视线到
// 太阳的整条路不被本层挡才存在, 故只按单散射 Beer exp(-τ) 衰减 (不含两流逃逸地板,
// 那是漫射本底的量); 缝隙仍全透。满云拉满 τ≈258 → ≈0 ⇒ 太阳不再在满云上留亮峰。
float cloudSunTrans() {
    float densGain = lerp(1.0, 4.0, smoothstep(0.5, 1.0, density));
    float tau = density * 0.023 * densGain * 0.35 * cloudThick;
    float esc = lerp(1.0, exp(-tau), saturate(coverage));
    return lerp(1.0, esc, 1.0 - sunBelowLayer());
}

CloudLight cloudLightTerms() {
    // ── 光照三色 — 参考直译 (clayjohn v2 clouds.glsl L163-167): 全部取自
    // 天空模型采样, 与背景天空物理一致 (无白偏/elevK/加性橙/魔法常数) ──
    // sunUp 宽过渡 (-0.14→0.04): 切换点附近太阳贡献已≈0 (气团透射自然
    // 衰减), 云层海拔高 — 日落后仍受照 ~10° (#9625)
    float sunUp = smoothstep(-0.14, 0.04, sunDir.y);
    // #2524 晨昏因子: 太阳越接近地平线越强 (0.5→0.06 宽域缓变, 风主:
    // 白亮→橙红过渡要平缓), 乘 sunUp 夜间归零 (不误增强月光路径)
    float duskRim = (1.0 - smoothstep(0.06, 0.50, sunDir.y)) * sunUp;
    // 太阳直射色 = 气团透射色 (天顶暖白→低仰角橙红, 即参考 skyLUT(sunDir)
    // 前向散射峰的色彩等价, 低仰角自然橙红化); sunColor(白,2.6·sunUp) 载
    // 能量门控; #2100 ×3.0→×6.0 (#风主: 太阳对云层毫无影响): 实测中角度
    // HG 相位≈0.1 压扁直射 → sun 项与 amb 同量级 = 云无太阳方向性;
    // ×6 后向光侧云亮带明显 (sun:amb≈16:1 标定参考前向峰)
    // #2524 晨昏金边色深橙红化 (风主: 金边橙红饱和度不够→纯红过冲二调):
    // 薄缘亮环 HDR>6 后 ACES 白点把透射比洗成黄白 — 云直射色 G/B 线性
    // 压低 55%/85% (保留 G 分量 = 橙红而非纯红) + 增益 ×6→×7.5 随太阳
    // 降低 (金边更亮更红)
    float3 atmoT = sunColor * skSunTransmit(sunDir.y, turbidity);
    atmoT.g *= 1.0 - 0.55 * duskRim;
    atmoT.b *= 1.0 - 0.85 * duskRim;
    float3 atmoSun = atmoT * lerp(6.0, 7.5, duskRim) * sunUp
                   + moonColor * moonI * 0.75 * (1.0 - sunUp);
    // 天空环境光 — #2100 量级重标定 (#9800 灰白贴片无立体根修): 参考
    // sun:amb ≈ 10:1 (amb=LUT(up45)×0.05 vs sun=LUT(sunDir)×0.1×E), 直射
    // 主导明暗结构; 旧 ×3.25 使 sun:amb≈3:1 = 环境光淹没直射衰减的明暗
    // 对比 (云体只剩均匀灰白)。×1.3 → sun:amb≈8:1 (直射主导, 环境托底)
    // 天空环境光 — 物理大气辐射 (skSkyRadiance) ×1.8: 旧×1.3标定在旧膨胀辐射上,
    // 换物理辐射后同源补偿 (实测正午天顶45°亮度比≈1.4), sun:amb 直射主导结构不变
    // (#2873①) 采样方向 = 光源方位侧 45°仰角 (太阳/月亮同域, 漫射最亮侧)
    float3 lAz = lightAzUnit((sunUp > 0.5) ? sunDir : moonDir);
    float3 ambS = skSkyRadiance(dirAtElev(lAz, 0.7071), sunDir, turbidity,
                                moonI, moonColor) * 1.8;
    ambS = lerp(ambS, float3(length(ambS), length(ambS), length(ambS)), 0.5);
    // 地面反弹 — #2100 参考直译 (L166-167): LUT(down45°)×5×0.05=×0.25 混
    // 暗棕 ground_color(0.27,0.19,0.03); 参考 LUT 下半球=地面方向暗辐射。
    // 旧 ×1.30 权重 × skSkyRadiance 下半球地平亮色收敛 = 云底亮蓝灰
    // (顶:底≈1.5:1) vs 参考云底暗棕 (4:1+) = 无底部阴影无体积感
    static const float3 kGndAlbedo = float3(0.27, 0.19, 0.03);
    // 地面反弹 — 物理辐射 ×0.45 (旧×0.25在旧膨胀辐射上, 实测地平线方向亮度比≈1.8
    // 同源补偿); 混暗棕 ground albedo → 云底阴影层次保留
    // (#2873①) 方向 = 光源方位侧 -14° (地面反照侧), 不再固定 +X
    float3 gndS = skSkyRadiance(dirAtElev(lAz, -0.25), sunDir, turbidity,
                                moonI, moonColor) * 0.45;
    // (#2873 风主令#14446①②③) 层底受照主源根修 — 云底面法向朝下, 直射光只能来自
    // 层下方半球 (地平辉带/雾霭前向散射 + 地面反照), 旧式把该辐射连乘两次衰减
    // (horLit×0.28 → 再与暗棕地反照 lerp 0.5) → atmoGnd≈(0.14,0.06,0.02), 而 march
    // 在层底首交面 hf≈0 → 全部环境能量走 Gacc×atmoGnd → 云底整体读作暗棕灰斑块
    // (与太阳方位几乎无关 = 「伪造阴影」), 低日更「过于暗淡」。
    // 现: 晨昏时以向阳方位地平辉带辐射为主体 (×0.75), 棕反照混比降到 0.22;
    // 昼间 (duskGnd=0) 保持已验收语义不变。
    // (#2873 风主令#14506①) 门控改为「太阳是否位于层底下方」(见 sunBelowLayer):
    // 太阳在层上方时层下半球无辉带可入 → 满铺厚云趋近全黑; 太阳在层下方 (黄昏)
    // 时辉带仍照亮云底 → 天空保持正常橙色。旧 altOpen 只看云底高度 (alt>0 即全开)。
    float duskGnd = (1.0 - smoothstep(0.02, 0.22, sunDir.y)) * sunBelowLayer();
    float3 horLit = skSkyRadiance(dirAtElev(lightAzUnit(sunDir), 0.02), sunDir,
                                  turbidity, moonI, moonColor) * skHorizonAmbGain;
    gndS = lerp(gndS, horLit * lerp(0.28, 0.75, duskGnd), duskGnd);
    float3 atmoGnd = lerp(gndS, kGndAlbedo * length(gndS), lerp(0.5, 0.22, duskGnd));
    // 远距大气透视雾色 (#2873 移入打包: 旧在 march 输出端与 Lacc 混合,
    // 烘焙后随快照冻结; 现合成端按 live 太阳色 + dome 存储遮挡施加)
    float3 hazeCol = skHorizonColor(sunDir, turbidity, moonI, moonColor);
    CloudLight c;
    c.sun = atmoSun; c.amb = ambS; c.gnd = atmoGnd; c.haze = hazeCol;
    c.gloom = cloudGloom();
    c.sunTrans = cloudSunTrans();
    return c;
}

float4 main(PS_IN i) : SV_Target {
    // (#2873) 重光照常量打包 pass (2×2 RT, lightPack=1): 只写四个逐帧 uniform
    // 光照项, dome 方向/形态采样整段跳过 — 打包布局见 cloudLightTerms 注释
    if (lightPack > 0.5) {
        CloudLight c = cloudLightTerms();
        if (i.pos.y < 1.0)
            return (i.pos.x < 1.0) ? float4(c.sun, c.amb.x)
                                   : float4(c.amb.g, c.amb.b, c.gnd.r, c.gnd.g);
        return (i.pos.x < 1.0) ? float4(c.gnd.b, c.haze.rgb) : float4(c.gloom, c.sunTrans, 0, 0);
    }

    // (#3082 W) 天气场烘焙 pass — r11.z = bake RT 边长; 烘焙域按 xz/6000 索引对齐消费端
    // uv (风时刻偏移在 bake 端折入 wq), 输入全为冻结快照 CB → 与该周期各块 march 同源
    if (weatherPack > 0.5) {
        float2 uvb = i.pos.xy / r11.z;
        float2 wq = (uvb - 0.5) * (2.0 * weatherQ) - windVec * time / 6000.0;
        float ct, wbv;
        weatherCore(wq, ct, wbv);
        return float4(ct, wbv, 0.0, 0.0);
    }

    // #2100 dome 架构 (参考 cloud_sky.gd: 768² 八面体半球全景纹理, 分块
    // 更新): 本 pass 画的是 dome 的一个子块 — 方向 = skOctDecode(uv)。
    // ⚠️ SV_Position 对 PS 是 RT 绝对坐标 (已含 drawQuadSub viewport 偏移
    // bx/by) — 旧式 (i.pos.xy + r11.xy) 双重偏移使除 (0,0) 外全部块 duv>1
    // → skOctDecode rd.y<0 → 地平线门控清零 = dome 整体空白 (cov 0~0.95
    // 屏幕无云, 0.95 的"阴天感"实为风暴压暗因子) 的根因
    float2 duv = i.pos.xy / r11.z;   // xy=dome绝对像素, z=dome尺寸
    float3 rd = skOctDecode(duv);
    // 仰角门限按几何推 (下方 t0>farM 自裁): 旧固定 rd.y<0.015 使云底贴不到地平线
    // (风主令: 云底高度=0 时云层底部应连着地平线 → alt=0 时 t0=0, 全仰角皆可穿层)
    if (rd.y <= 0.0002) return float4(0, 0, 0, 0);
    float2 iuv = duv;   // 闪电闪点用 dome uv (CPU 端已换算)

    // 云层平板相交 (相机 y=0)
    float t0 = cloudBase / rd.y;
    float t1 = (cloudBase + cloudThick) / rd.y;
    float farM = farKm * 1000.0;
    if (t0 > farM) return float4(0, 0, 0, 0);
    t1 = min(t1, farM);

    // (#2873) 光源方向只用于向光 od 采样 (自阴影空间分布); 直射色/环境色/相位/
    // 远距雾化全部移出 march → 打包 pass + ps_sky 合成端实时重光照
    // (旧: 光照烘进 dome 纹理, 太阳移动要等整周期分块 march + crossfade
    //  ≈0.6s 才照亮 = 风主#14446)
    // sunUp 宽过渡 (-0.14→0.04): 切换点附近太阳贡献已≈0 (气团透射自然
    // 衰减), 云层海拔高 — 日落后仍受照 ~10° (#9625)
    float sunUp = smoothstep(-0.14, 0.04, sunDir.y);
    float3 L = (sunUp > 0.5) ? sunDir : moonDir;

    // 步进 — 参考直译 (clouds.glsl march L174-175): 均匀步距 ss = span/steps,
    // 起点逐 texel hash 抖动。旧「近细远粗指数增长 + 空气段×4跳步」使采样步距
    // 沿视路系统性变化 (厚层掠射达数百 m)，噪声格线拍频随距离渐变 → 层叠纹。
    float nSteps = clamp(steps * 3.0, 36.0, 256.0);
    float spanM = min(t1, farM) - t0;
    // (#2873) 本视线生成圆棍几何 (与 cloudShape 共用 trailRodGeo/trailField):
    //  ① 笔迹样本的向光光学尺度按球自身 (bGen/thGen), 不吃整层平板光程 (否则密度
    //     越高越被压黑 #14590);
    //  ② 步距门控 — 生成体沿视线只有 ~2rW, 步距大于它会一步跨掉整段 (「划了看不
    //     到」#2851) → 该方向确有材质时把步距压到 ≤0.5·rW (无笔迹时完全不变)。
    float bGen = cloudBase, thGen = cloudThick;
    float genDensK = kTrailDensityFrac;   // 「原生一半」消光系数 (形态/侵蚀保持原生标度)
    TrailRay trRay;                       // (#3082 T) 视线级 trail 常量 (整条视线一次算好)
    trRay.tr = float4(0.0, 0.0, 0.0, 0.0);
    trRay.dC = -1.0f; trRay.rW = 8.0f; trRay.yC = cloudBase;
    if (brushOn > 0.5) {
        trRay.tr = trailField(rd);        // 方向域沿视线恒定 (与旧每视步 trailField(p) 同值)
        trailRodGeo(rd.y, t0, t1, trRay.dC, trRay.rW, trRay.yC);
        bGen = trRay.yC - trRay.rW;
        thGen = 2.0 * trRay.rW;
        // 「原生一半」= 消光系数分数 (kTrailDensityFrac)；σ 不再按参照光程折算放大
        // (旧 σ×4500/(2rW) ≈2.25~4.5 = 生成云比原生云更浓的根因 #3128)
        genDensK = kTrailDensityFrac;
        // 步距门控 — 笔迹单体沿视线只有 3~9km, 天然步距(数百 m~km)会一步跨掉它或把
        // 内部噪声积分平均化 → 该方向确有材质时把步距压到 ≤300m (≈基础噪声纹素,
        // 单体内部真实分异; 无笔迹时逐位不变)
        if (trRay.dC > 0.0 && spanM > 300.0 && trRay.tr.r > 0.02)
            nSteps = min(256.0, max(nSteps, spanM / 300.0));
    }
    float dt = max(5.0, spanM / nSteps);
    float ign = skHash12(i.pos.xy * float2(1.0, 1.7) + 3.7);
    float t = t0 + dt * ign;

    // (#2873) 相位 (三叶 max + 银边窄叶) 与光源色同移到 ps_sky 合成端 —
    // 相位只依赖 (视方向 rd, 光源方向 L), 每 dome texel 恒定, 移出后与
    // Σw·beers(od) 基相乘数学等价; 参考注释见 ps_sky.hlsl 云重光照段
    // (云内闪电 #10323 本就移到合成端 live 施加, march 侧无闪照项)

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
    // (#2873 风主令#14446) dome 输出 = 「与光源无关的散射基」四分量 (合成端实时重光照):
    //   r = Σ w·beers(od)      直射标量基 (w=T_prev(1-dT), Σw = 1-T_final)
    //   g = Σ w·(1-sF)·ambMul  地面反弹基 (sF=高度混合因子)
    //   b = Σ w·sF·ambMul      天空环境基
    //   a = 1 - T              遮挡度 (语义与旧一致; 远距雾化衰减移到合成端)
    // atmoSun/ambS/atmoGnd/phase/haze 每 texel 恒定 → 提出求和号后严格等价
    // (#2873④ 风主令#14565) 生成云无独立 pass: cloudShape 只把笔迹的「范围 +
    // 一半密度」注入原生场值, 本 march/光学/累积链对天然云与笔迹完全同式。
    float Dacc = 0.0, Gacc = 0.0, Vacc = 0.0;
    float Tn = 1.0;                             // 视透射
    float band = 0.0;                           // 本采样点笔迹占据度 (光 od 不需要)

    // 采样核 mip — 均匀步距对应恒定预滤波级 (基础 texel 97.66m, detail 域
    // cloudShape 内自动 +log2(6.25))。旧版按沿程增长的 dt 逐级加大 mip =
    // 侵蚀/形态尺度随距离系统性放大 = 贝壳状层叠纹的结构来源之一。
    float viewLod = skLodFor(dt);
    // (#2873 风主令#14506①a / #15862) 层整体遮蔽系数 (见 cloudGloom) — 每视线常量，
    // 在循环内只压「层顶以上天球来的漫射项」；直射基 Dacc 的遮挡已由 lightOpticalDepth
    // 逐样本沿程计入，不再乘 gloom (双重计数)。
    const float gloom = cloudGloom();
    // (#15862) 覆盖率→掩码门限分位的**实测标定映射** — 滑条语义 = 天空被云
    // 覆盖的百分比。管线响应 (面积门限→形态筛→march 累积) 强凸: 幂律被
    // 复合非线性淹没 (幂 1.4 实测全档仍过冲 1.1~2.3×) → 21 点**实测逆映射
    // LUT** (fine.py 全档标定 T(covMap) 单调曲线, LUT=T⁻¹, 回代误差 <0.1%)。
    // 高段 0.95+ 管线饱和 (covMap≥0.73 起满铺) — 滑条 0.95~1.0 间不可分辨
    // (感知容差内), 端点 0→0 晴空 / 1→1 满铺。
    float covMap = covMapLookup(saturate(coverage));
    // (#15862) nCell 上限 8 / 团簇尺度 1000m: 低仰角 march 累积实测放大 ~6-8×,
    // 压制不足高段早饱和 (1250/≤6)、过头中段稀疏 (800/≤10) — 实测迭代定标。
    // (nCell32 试验结论: 低仰角地平带命中平台 (t∈[0.98,1] vis 恒 ~0.08) 源于
    // 视程串联数超 8, 上限 32 可破平台但全档 LUT 须重标; 当前以 8 交付 —
    // 低段 0.04~0.07 档过冲 1.3~1.9× (地平带视程饱和, 观感容差内), 中高段精确)
    float nCell = clamp(spanM / 1000.0, 1.0, 8.0);
    float covEff = 1.0 - pow(1.0 - covMap, 1.0 / nCell);

    [loop] for (int s = 0; s < 256; s++) {
        if ((float)s >= nSteps || Tn < 0.02) break;
        float3 p = rd * t;
        // (#2795) 天气图每视步查询一次, 光 od 7 采样共享 (见 weatherAt)
        float4 wGrad;
        float wWb;
        weatherAt(p.xz, wGrad, wWb);
        // 天然云与笔迹同一密度链 (笔迹只注入范围 + 一半密度, 见 cloudShape)
        float d = cloudShape(p, viewLod, rd.y * dt, band, trRay, wGrad, wWb, covEff);   // dy=步竖向位移
        if (d > 0.005) {
            // (#2873⑤/#3128) 生成云密度 = 原生一半 — densK 消光系数分数施加,
            // 形态场与天然云同标度 →
            // 同一团簇/侵蚀/明暗机制, 浓淡严格随 density 滑条单调、与仰角无关。
            float densK = lerp(1.0, genDensK, saturate(band));
            float od = lightOpticalDepth(p, L, wGrad, wWb, densK, viewLod,
                                         lerp(cloudBase, bGen, saturate(band)),
                                         lerp(cloudThick, thGen, saturate(band)), trRay,
                                         covEff);
            // ── 参考直译 (clayjohn v2 L201-204): 双 Beer·Powder 联合
            // (无 1.45 增益) — 薄缘 od<1 亮环 0.47~0.77 / 云体 od>3 →0.1
            // = 锐利明暗对比 (立体感主源) ──
            // (#2873 风主令#14446①②) 光学厚介质的多次散射照明 — 根修
            // 大厚度/高密度层向光光程 od 达数十~数百: 单散射 Beer·Powder 归零 →
            // 受照面全无直射, 深部环境光又被旧 ambMul 压到地板 → 「云底没有全部
            // 照亮」+「明暗为固定位置伪造阴影」+「低日过暗」。
            // 物理: 云滴单次散射反照率 ω≈0.99, 光学厚层内的辐射由多重散射维持
            // (两流/扩散近似: 随层光学厚度趋饱和而非继续变黑); 掠射低日另有隙光与
            // 地平晨昏带侧向泄漏 → 门限 od0 随太阳仰角降低。
            // 薄云 (od≤od0) thick=0 → Beer·Powder 明暗对比逐位不变 (#2840/#2842
            // 已验收的立体感与暗部消光不回归)。
            float leak = 1.0 - smoothstep(0.02, 0.35, sunDir.y);
            float od0 = lerp(22.0, 8.0, leak);
            // (#2873 风主令#14506①) 层内可用漫射光源 = 缝隙透入 (1-coverage) +
            // 太阳位于层底下方时的层下半球 (辉带/地面反照)。黄昏太阳在层下 → 仍有
            // 0.6 份额 → 云底受照、天空保持正常橙色。
            float msIn = saturate((1.0 - saturate(coverage)) * 0.8
                                  + sunBelowLayer() * 0.6);
            // (#15862) 层顶受照的多次散射向下输运 — 云滴 ω≈0.99 保守散射：阳光照到
            // **层顶**后大部分被散射回层内并从层底逃逸，与「缝隙透入」无关。旧式漫射源
            // 只给缝隙 (1-cov)，cov=1 → msIn=0 → 满铺阴天塌成黑幕；现满铺云底读作亮灰
            // (物理：阴天天空比蓝天更亮)。只在太阳位于层上方时成立 (层下走 msIn 辉带项)。
            float msDeck = (1.0 - sunBelowLayer()) * 0.55;
            float thick = saturate((od - od0) / 60.0) * max(msIn, msDeck);
            // (#15862) 满铺阴天的亮灰来自**层顶受照直射经多次散射向下输运** (msDeck →
            // thick → beersT 地板)，与缝隙透入同源走直射基 Dacc (色 = atmoSun，白灰)；
            // 旧式 thick 只乘 msIn，cov=1 时 =0 → 云只剩被 gloom 压暗的蓝天漫射 = 暗蓝幕。
            float thickA = saturate((od - 2.5) / 25.0);         // 漫射穿透份额 (msIn 在消费端乘)
            // 直射散射基 — Beer 透射 exp(-0.35·od) 单调: 云顶/薄缘 od≈0 → 受照最亮,
            // 层底 od 大 → 最暗 (κ=0.35 标定: od=0.5→0.84 / od=1→0.70 / od=3→0.35)。
            // (#15862) 地板含**层顶受照向下输运**份额 (msDeck·thickA·0.6) — 厚层满铺时
            // 云体读作亮灰白 (阴天)，旧地板 kMsSun·thick 仅 ~0.007 → 云只剩蓝天漫射 =
            // 蓝灰幕，覆盖率拉满看不出「白云蔽天」。
            float beersT = max(exp(-od * 0.35),
                               max(kMsSun * thick, msDeck * thickA * 0.6));
            // 环境光: 地面反弹→天空环境 按高度全域混合 (参考 L206);
            // 不乘 Beer (clayjohn v2 — 云底亮柔不剪影)
            float hf = saturate((p.y - cloudBase) / max(cloudThick, 1.0));
            // (#2873①② 根修) 光学厚层的漫射逃逸辐射 — 云滴单次散射反照率 ω≈0.997,
            // 光在层内**不被吸收而是多次散射**, 终将从层底逃逸 → 厚云底读作中灰
            // 而非黑 (旧地板 kMsAmb*thickA*(0.35+0.65leak)*msIn 在昼间仅 0.067,
            // 高日厚层整幅塌成均匀暗幕 = 「云不可见」)。现份额 0.75×msIn (缝隙/
            // 下层半球泄漏决定可用辐射) ×(0.5+0.5leak)。od≤2.5 (薄云) 逐位不变。
            // (#15862) gloom (层面积平均透射) 只压**层顶以上天球来的漫射**；层顶受照
            // 多次散射向下输运 (msDeck) 是本层自身散射出的辐射，不再被本层遮蔽二次压暗。
            float ambMul = max(0.05 + 0.95 * exp(-max(od - 2.5, 0.0) * 0.45),
                               kMsAmb * thickA * msIn * (0.5 + 0.5 * leak)) * gloom
                         + kMsAmb * thickA * msDeck;
            float sF = smoothstep(0.0, 1.0, hf);   // 地面反弹↔天空环境混合因子
            // (#2873②) 低日层底的天光输运泄漏: 掠射直射进不了层底半球, 晨昏地平
            // 辉带经缝隙/多次散射横向铺到层底 → 层底不再只吃暗棕地照 (昼间 leak=0
            // 保持已验收混合不变)。
            sF = saturate(sF + 0.35 * thickA * leak * msIn);
            // ── 参考直译能量守恒 (L207-210): 每步散射=吸收比例(1-dt),
            // 密度只控 T 衰减; 相位只在直射项 (环境光无方向性) ──
            // (#2870 风主令#14435: 生成云恢复 78aed96 效果) 撤 #14287 视消光
            // 折算 (78aed96 全额消光, 生成材质浓度由 1/3 幅单独承担)
            float dT = exp(-d * extK * densK * dt);   // 视消光 (天然云与笔迹同式, 一半密度经 densK)
            float w = Tn * (1.0 - dT);          // 本步散射能量权重 (#2873: 与光源无关)
            Dacc += w * beersT;
            Gacc += w * (1.0 - sF) * ambMul;
            Vacc += w * sF * ambMul;
            Tn *= dT;
        }
        // 步进 (参考同构: 均匀 ss, 逐 texel 相位 ign 去行相干; ±18% 均值不变)
        t += dt * (0.82 + 0.36 * frac(ign * 7.31 + float(s) * 0.618034));
    }

    // (#2873) 远距大气透视 (雾化 + 遮挡衰减 + 视程消光) 在 ps_sky 合成端: 雾色取 live
    // 太阳/月亮辐射 (打包 haze 项), 视程透射 = skCloudTrans(distKm, turbidity),
    // distKm = t0/1000 (t0=cloudBase/rd.y, ≤farM) — march 端只出散射基与遮挡
    // (#15862) gloom 已在循环内按项施加 (天球漫射压暗 / 层顶输运不压)，输出不再整幅乘
    // (#2873 风主令#14446) 笔迹与天然云同链累积 → 四分量直接输出 (笔迹不再预除
    // gloom/sunTrans: 遮蔽关系与天然云一致, 满云内部不再浮出无光照的白平面)
    return float4(Dacc, Gacc, Vacc, 1.0 - Tn);
}
