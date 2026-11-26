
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
    float4 r12;  // #2589 x=实时连续演化相位 morphLive (不随快照冻结, 逐帧积分)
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
#define morphLive     r12.x   // #2589 实时连续演化相位 (CPU逐帧积分, 不随快照冻结)
#define brushOn       r12.y   // #2663 云层轨迹交互 (0=跳过采样, 帧级coherent分支)
#define brushK        r12.z   // (#2851 起未用: 竖向窗改族别公式 skTrailRod, 粗细只由
                            //  主场径向剖面承担) — CB 槽保留原布局供诊断回读
#define cflashI       r10.y
#define cflashX       r10.z
#define cflashY       r10.w
#define lightPack     r16.x   // (#2873) 1=重光照常量打包 pass (见 cloudLightTerms)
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
// (#2795) 天气图查询 — 从 cloudShape 抽出的纯 p.xz 缓变场 (5km 特征尺度):
// 高度剖面四门限 grad + 覆盖场 wb。抽出动机: lightOpticalDepth 每视步调
// cloudShape 7 次 (6 步+远采样), 每次重算 6×skFbm2 天气链 = march 主成本
// (216 步 × 8 次 × ~500 ops ≈ 每 px 95 万 ALU)。光程 ≤0.5×层厚 (数百 m)
// << 5km 特征尺度 → 光采样点共享视点天气 (Δgrad/Δwb <1%, od 内不可辨);
// 视 march 每步仍精确计算, 天气计算量 8→1/步, 形态逐点公式零改动。
void weatherAt(float2 xz, out float4 grad, out float wb) {
    float2 wq = (xz - windVec * time) / 6000.0;
    // 演化 (#9649→#2100→#2589 r2): 变形场双固定场crossfade — 历史: time线性
    // 平移=剪切无界累积拉斜; 闭环圆周平移(cos/sin, r1)=采样域平移, e=1时
    // 平移速度>风速 → 云飘向偏离风向且随相位转动 (风主#12266实测"飘向随
    // 随机变化"), 快照冻结下平移跳变=阶梯感放大时尤甚 (r1被否根因)。r2:
    // 零平移纯形态演化 — 两组固定fbm场按 morphLive(实时连续相位) 的 cos
    // 包络交叉淡化: 场值插值路径上每点都是合法云分布 = 天气图原地重组
    // (云团生长消亡), 无任何位置分量; cos 在 wrap[0,1) 无缝, e=0 冻结
    float mfade = 0.5 - 0.5 * cos(morphLive * 6.2831853);
    float2 morphA = float2(skFbm2(wq * 0.55 + 5.2, 2, 2.5, 0.55),
                           skFbm2(wq * 0.55 + 9.7, 2, 2.5, 0.55)) - 0.44;
    float2 morphB = float2(skFbm2(wq * 0.55 + 77.3, 2, 2.5, 0.55),
                           skFbm2(wq * 0.55 + 41.9, 2, 2.5, 0.55)) - 0.44;
    float2 morph = lerp(morphA, morphB, mfade);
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
    float cloudType = lerp(0.18 + 0.30 * wN, 0.62 + 0.38 * wN, dev);
    float wS = 1.0 - saturate(cloudType * 2.0);
    float wSC = saturate(1.0 - abs(cloudType - 0.5) * 2.0);
    float wC = saturate(cloudType - 0.5) * 2.0;
    grad = float4(0.02, 0.05, 0.09, 0.11) * wS
         + float4(0.02, 0.20, 0.48, 0.625) * wSC
         + float4(0.01, 0.0625, 0.78, 1.0) * wC;
    // 覆盖场 — #2845 饼干化根修: 参考 weather.bmp B 通道实测 μ0.577 σ0.174
    // ∈[0.07,1] **平滑连续** (特征 ~2km), wc=coverage·wb 随位置缓变 → coverage
    // remap 门限 (1-wc) 在空间中起伏 → 云团顶/底轮廓 = 噪声等值面。旧式
    // saturate((v-0.30)*4) 把同一 fbm 二值化: 成片 wb=0 (全空) / wb=1
    // (wc=coverage 均质) → 天气单元内 base·g 全域越过门限 = 满幅均质雾块,
    // 竖向轮廓只剩等高度 g 斜坡 → 平顶平底圆盘 (风主#2845 红圈)。
    // 改为 σ对齐线性映射 (参考同分布); 滑条抬升保留原语义 cov²→wb=1
    // (cov=0 空 / cov=1 门限 0 = 阴天满覆盖)。
    wb = saturate(0.577 + (skFbm2(wdq + 77.7, 2, 2.5, 0.55) - 0.425) * 1.462);
    wb = lerp(wb, 1.0, saturate(coverage) * saturate(coverage));
}

// ----------------------------------------------------------------------------
// 云密度场 — #2100 参考直译 (clayjohn v2 clouds.glsl density() L109-137):
// 基础形状自侵蚀 → 云型高度梯度 → coverage 直乘 → 小尺度侵蚀+高度反转
// → 高度 pow。coverage 低 = 真稀疏 (直乘, 非阈值); density = 消光标度
// (extK 链, 风主认可光影版语义)
// lod = 基础域 mip 级 (采样核随步距/散布选级); detail 域 (qd=q·6.0 = 参考
// small_scale 1km 标度) 自动 +log2(6.25)=2.644 级，两域采样核世界尺度一致。
// band = 笔迹(云交互)占据度 (0=无笔迹); #2851 起占据度 = 视线投影圆盘 × 族别竖向窗
// (#2795) grad/wb = 调用方传入的天气图 (视点查询值, 光 od 共享复用)
float cloudShape(float3 p, float lod, float dy, out float band,
                 float4 grad, float wb) {
    float hf = saturate((p.y - cloudBase) / max(cloudThick, 1.0));

    // 风偏移: 采样域取 -wind → 云团沿 +windVec 漂移 (与雨/浪同向)。
    // #2100 风速标度统一: march ×1.0 = 合成端 advection ×1.0 (零跳变)
    float3 q = p - float3(windVec.x, 0.0, windVec.y) * time;
    q *= 1.0 / 6000.0;
    // 3D 纹理域: 128³ = 12.5km (q 单位 6km → ×0.48 = 1 周期/12.5km)
    float3 nq = q * 0.48;

    float g = smoothstep(grad.x, grad.y, hf) - smoothstep(grad.z, grad.w, hf);

    // ── #2851 云交互 = 方向域单采样双通道 (规则见 sky_common.hlsl skTrailRefH) ──
    // ── (#2870 风主令#14435/#14436) 云交互双链分离 ──
    // 生成链 (78aed96 原式恢复): 天然云链的体积足迹 (管剖面 skTrailTubeRho,
    //   管底缘=视线与云层体积首交点 → 屏幕下缘贴住鼠标指向处; 半径=沉积
    //   时记录) + 等效覆盖率抬升; 噪声团簇/detail 侵蚀/hf 受光梯度/银边/雾化
    //   全走天然云链 — t8 生成场 (世界XZ 平面交点域) + t9 半径记录场。
    // 驱散链 (9dc0 保持): t10 驱散场 (视线域 skTrailRayC) — G 通道整条视线
    //   清零 (#14283) + AABB 羽化域剔除 (#2863); 驱散同时经年龄序削生成
    //   材质 (9dc0 驱散语义「生成材质一律清零」)。
    float bandMask = 0.0;
    float trHole = 0.0;
    float rho = 2.0;      // 生成链圆截面归一距离 (天然像素不用)
    float trGenB = 0.0;   // 生成场 B 通道 (生成年龄 — 驱散段年龄序用)
    if (brushOn > 0.5 &&
        p.x > trailGenAabb.x && p.x < trailGenAabb.y &&
        p.z > trailGenAabb.z && p.z < trailGenAabb.w) {
        // 生成链: 世界 XZ 直采 (78aed96 域) + 风补偿
        float2 tuv = (p.xz + trailGenOff.xy + 40960.0) * (1.0 / 81920.0);
        float2 ef = smoothstep(0.0, 0.03, tuv)
                  * (1.0 - smoothstep(0.97, 1.0, tuv));
        float4 tr = trailT.SampleLevel(sampTrail, tuv, 0) * (ef.x * ef.y);
        trGenB = tr.b;
        // #2730 (风主令: Shift 时已生成带体不得变厚): 半径读**沉积时记录** (米),
        // 不用当前滑条/Shift 生效值 brushK
        float4 trR = trailRadT.SampleLevel(sampTrail, tuv, 0);
        float rWorld = max(trR.r, 8.0);
        float rhoV = skTrailTubeRho(p, cloudBase, cloudThick, farKm * 950.0,
                                    rWorld);
        // 圆截面: 水平归一距离取自场核径向衰减 (核心=0 → 壁=1), 与竖向取 max
        rho = sqrt(rhoV * rhoV + (1.0 - min(1.0, tr.r)) * (1.0 - min(1.0, tr.r)));
        bandMask = min(1.0, tr.r * 2.0) * (1.0 - smoothstep(0.45, 1.0, rho));
        // (#13769风主令: 生成云块状不可接受) trail场40m/texel的覆盖格子
        // 在带体上呈现块状拼接 — 3D噪声(基础形状同纹理不同频)调制打散:
        // 均值≈0.98 (0.7~1.25, 高值侧截断), 格子边界→絮状过渡; 噪声冻结
        // 于结构域q(风移一致) → 与带体同步演化不闪烁
        float bmN = cloudNoiseT.SampleLevel(sampCN, nq * 2.9 + 31.0, lod).b;
        bandMask *= saturate(0.7 + 0.55 * bmN);
    }
    // 驱散链 (9dc0 原式): 视线域采样 + AABB 羽化 + 整条视线清零
    if (brushOn > 0.5 && p.y > 1.0) {
        float2 cRay = skTrailRayC(p);
        // (#2863) AABB 剔除改距离域羽化: 域边缘 3% 带 smoothstep 软过渡 —
        // 场值在椭圆边缘本已渐零(数学等价), 但任何残余域估计误差(AABB 余量
        // /风扩滞后)在硬比较边界会切出矩形台阶 = march 端块状硬边界根因之一;
        // 羽化后边界贡献连续归零, 剔除优化保留(domW≈0 早跳过)。
        float2 domLo = float2(trailAabb.x, trailAabb.z);
        float2 domHi = float2(trailAabb.y, trailAabb.w);
        float2 tD = (cRay - domLo) / (domHi - domLo + 1e-9);
        float2 eD = smoothstep(0.0, 0.03, tD) * (1.0 - smoothstep(0.97, 1.0, tD));
        float domW = eD.x * eD.y;
        if (domW > 0.001) {
            float2 tuvD = (cRay + float2(trailOffX, trailOffY) + 40960.0)
                        * (1.0 / 81920.0);
            float2 efD = smoothstep(0.0, 0.03, tuvD)
                       * (1.0 - smoothstep(0.97, 1.0, tuvD));
            float4 trDis = trailDisT.SampleLevel(sampTrail, tuvD, 0) * (efD.x * efD.y);
            trHole = trDis.g * domW;
            // (#2870) 9dc0 驱散语义: 驱散同时削生成材质 (「相机↔鼠标点云底
            // 部3D位置整条直线上的天然云与生成材质一律清零」#14283); 年龄序
            // #13326: 只削比空洞更旧的带体, 空洞后新笔迹不被残留 G 逐帧吃掉
            if (bandMask > 0.0)
                bandMask *= 1.0 - trDis.g * saturate(trGenB - trDis.a);
        }
    }
    band = bandMask;
    // #2730 (风主令: 带体不得与云厚强相关): 笔迹像素的高度因子用**自身圆剖面**
    // (中心 0.5=致密, 壁 0.15=絮散), 不吃天然层 hf=(p.y-cloudBase)/cloudThick →
    // 侵蚀强度/密度 pow/受光不再随 cloudThickness 漂移 (78aed96 原式)
    float hfE = (bandMask > 0.001) ? clamp(0.5 - 0.35 * rho, 0.0, 1.0) : hf;
    // 早退: 天然云型无占据且此处无笔迹足迹 → 不采基础纹理 (晴空零成本)
    if (g <= 0.0 && bandMask <= 0.0) return 0.0;

    // 基础形状 + 自侵蚀 (#2100 3D 纹理): R=PW 形状, GBA=worley fbm 侵蚀
    // (参考 L117-122: fbm=g·0.625+b·0.25+a·0.125; base=remap(R, -(1-fbm),1))
    // #2589 r2: 结构域采样坐标固定 — 旧闭环圆周平移(半径0.5×12.5km域=
    // 6.25km平移)是云轮廓主体位移: e=1时平移速度0.98km/s>风速0.75 → 飘向
    // 偏离风向且随相位转动(风主#12266"飘向随机变化"主源), 快照冻结下
    // 147m/周期位置跳变=放大时阶梯感主源。云团大形态静止(只随wind平移=
    // 飘向恒=风向), 演化由morph域(weather图重组)承担
    float4 nT = cloudNoiseT.SampleLevel(sampCN, nq, lod);
    float n = nT.r;
    float e = nT.g * 0.625 + nT.b * 0.25 + nT.a * 0.125;
    float base = skRemap(n, -(1.0 - e), 1.0, 0.0, 1.0);

    // ── coverage — #2100 参考直译 (clouds.glsl L123-125) ──
    // weather_coverage = coverage · weather.b; remap(base·g, 1-wc, 1)·wc
    // (wb 覆盖场已由 weatherAt 计算/传入 — #2795 光 od 共享视点天气图)
    // 天然覆盖场 (空洞 G 削减天然云 = 驱散穿透云层语义)
    float wc = saturate(coverage) * wb * (1.0 - trHole);
    // #2730: 笔迹足迹内等效覆盖率抬到满 (门限全开 → 连续), 幅度仍 min(wc,0.35) 且
    // 消光 extK∝density → 浓淡跟随云密度滑条 (无材质满幅/无消光增益 = 风主两令)
    wc = max(wc, bandMask);
    float gEff = max(g, bandMask);
    base = skRemap(base * gEff, 1.0 - wc, 1.0, 0.0, 1.0);
    // #2100 覆盖率≠密度 (风主: 提高覆盖率不应该提高密度): 旧 base·wc 使
    // cov→1 局地密度→饱和 (厚重/黑)。密度幅度封顶 0.35, 填充由 remap
    // 门限承担 — cov 高只加填充区域, 不加单点厚度
    // #2730 (风主令: 笔迹带体密度 = 普通云密度的 1/3); (#2870 风主令#14442:
    // 再减半 → 1/6): 幅度仍走天然链 min(wc,0.35), 消光/自阴影同比例减淡,
    // 且整体仍 ∝ density 滑条
    base *= min(wc, 0.35) * (bandMask > 0.0 ? (1.0 / 6.0) : 1.0);

    // ── detail 侵蚀 — 参考直译 (clouds.glsl L132 small_scale: p*0.001 = 1km
    // 重复域, 纹素 ≈15.6m; R通道 PW 花椰菜入 hfbm = r·0.625+g·0.25+b·0.125) ──
    // 旧域 q*1.8 (3.33km 重复) 比参考粗 3.3× → 侵蚀褶是数百 m 尺度的大褶,
    // 在掠射长视路上读作嵌套贝壳层纹 (云厚↑采样核随之放大、密度↑消光对比
    // 放大 → 越厚越浓越明显)。现 q*6.0 = p/1000m 与参考同标度。
    float3 qd = q * 6.0;
    // 上升流世界速度不变 (旧式在 3.33km 域折算 ≈1.15 m/s)，换算到新域
    qd.y -= time * 1.15 / 1000.0;
    // #2589 r2: detail域采样坐标固定 — 形态演化由 morph 域统一承担
    // #2845 mip 余量按各域纹素分别取: 基础域保持 ×2.6 (#2842 齿纹修复不变),
    // detail 域只需核≈步距 (纹素 = kNoiseTexelM/6.25 = 15.6m) →
    // lod_d = log2(d·1.0/15.6) = lod - log2(2.6) + log2(6.25) = lod + 1.267。
    // 旧式 lod+2.644 把 detail 核也拉到基础纹素×2.6 (≈98m): 侵蚀场被预滤波到
    // 均值附近 (实测 std 0.087→0.061, min 0.45→0.56) → 消蚀失去空间调制 =
    // 表面平滑无花椰菜突起、顶缘读作直线。掠射长视路 (dt 数百 m) 两式几乎
    // 同级 → #2842 层叠纹抗走样不受影响。
    float dlod = max(lod + 1.267, 0.0);
    float4 dT = cloudNoiseT.SampleLevel(sampCN, qd, dlod);
    float det = dT.r * 0.625 + dT.g * 0.25 + dT.b * 0.125;
    det = lerp(det, 1.0 - det, saturate(hfE * 4.0));
    // #2100 detFade 0.4地板+40km衰减: 旧 1-len/25000 使可见地平带(10-30km)
    // 细节侵蚀≈0 = 光滑透镜blob; 16F纹理+dome1152²下保留40%细节不闪
    // (步距抗混叠已由 mip 预滤波承担, 此处只保留幅度距离衰减)
    float detFade = max(0.4, saturate(1.0 - length(p) / 40000.0));
    // 侵蚀强度: 参考 hfbm·0.4·hf 满额; detailAmp滑条 0.75~1.75 增益带
    // (风主观值0.09 → ×0.84 ≈ 参考强度; 旧0.6~1.2带在0.09处仅0.65过弱)
    base = skRemap(base, det * 0.4 * hfE
                        * lerp(0.75, 1.75, saturate(detailAmp)) * detFade,
                   1.0, 0.0, 1.0);

    // 高度 pow (参考: pow(base, (1-hf)·0.8+0.5) — 底致密顶絮; 笔迹用自身剖面 hfE)
    return pow(saturate(base), (1.0 - hfE) * 0.8 + 0.5);
}

// 采样过滤 mip 基准 — 基础噪声纹素世界尺寸 (12.5km / 128 = 97.66m)。
// skLodFor(d): 以间距/散布 d 为等效采样核选预滤波级。余量取 ×2.6 —
// 盒滤波 (硬件三线性≈box) 通带边界≈核宽, sinc 旁瓣在 1.5×核宽处仍有 ~20%
// 幅度; 步距 S 只有当核 ≥2.6S 时旁瓣成分才满足 Nyquist (周期 ≥2S)。旧 ×1.4
// 余量下掠射长视路 (S≈100-190m) 残留 detail 旁瓣被高消光对比放大 = 齿纹。
// cloudShape 内 detail 域自动 +log2(6.25)。视/光 march 共用同一规则。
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
float lightOpticalDepth(float3 p, float3 L, float4 grad, float wb, float densK, float minLod) {
    static const float3 kRV[6] = {
        float3(0.0, 0.0, 0.0),
        float3(-0.506, -0.036, -0.862), float3(-0.325, -0.946, 0.014),
        float3(0.090, -0.274, 0.958),   float3(0.281, 0.424, -0.861),
        float3(-0.169, 0.147, 0.975) };
    // 平板几何光程 — hRem/|L.y| = p→层顶(顺光)/层底(逆光) 的层内剩余路程:
    // 云顶 ≈0 (受照最亮), 层底 = 厚/|L.y| (背光最暗) ⇒ 阴影正确落在云层**下方**
    // (旧固定 ls=thk/64 与高度无关 → 云顶也积累满程 = 「暗部出现在云层上方」)。
    float hRem = (L.y > 0.0) ? (cloudBase + cloudThick - p.y) : (p.y - cloudBase);
    float geoPath = min(max(hRem, 0.0) / max(abs(L.y), 1e-3f), cloudThick * 8.0);
    // 采样限程 — 低日掠射 geoPath 可达 8×层厚, 按全程步距密度采样会漂到数 km
    // 外的其他云团 = 「阴影偏离到云层外面」(风主令#14501)。现密度只在本点附近
    // ≤1.5×层厚内采样, 光程量级用 局部平均密度 × geoPath 还原 (平板假设:
    // 本云柱的密度沿光路近似延续)。
    float samplePath = min(geoPath, cloudThick * 1.5);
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
                         L.y * ls, odBand, grad, wb);
    }
    // 远采样 (参考 L195: 低频大尺度云柱自阴影, 密度 pow 高度衰减) — 同受限程约束
    float3 dp = p + L * min(ls * 18.0, samplePath);
    float dhf = saturate((dp.y - cloudBase) / max(cloudThick, 1.0));
    cd += pow(cloudShape(dp, max(skLodFor(ls * 18.0), minLod),
                         L.y * ls * 18.0, odBand, grad, wb),
              (1.0 - dhf) * 0.8 + 0.5);
    // σ 与视消光同源 (density·0.023·densGain·d), ρ̄ = 光路局部平均场密度:
    // od = σ·ρ̄·geoPath (旧 cd·ls 只计采样步距, 低估真实光程 ~3.4×)
    float rhoAvg = saturate(cd / max(lightSteps, 1.0));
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
//   pos(0,1)=(gnd.b, haze.rgb)      pos(1,1)=(gloom, 0,0,0)  (#2873①a 层整体遮蔽)
// 消费端见 ps_sky.hlsl 体积云合成。⚠️ 与 skSkyRadiance/skSunTransmit/
// skHorizonColor (天空背景同源) 及 ps_sky 消费式必须逐项一致。
struct CloudLight { float3 sun; float3 amb; float3 gnd; float3 haze; float gloom; };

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

// (#2873 风主令#14506①a) 层整体遮蔽系数 — 太阳位于层**上方**时, 到达层底以下的
// 直射通量 = 层的面积平均透射 = 缝隙全透 (1-coverage) + 覆盖区透射 T̄。
// T̄ = max(exp(-τ), 1/(1+τ/6)), τ = σ·⟨d⟩·thick (⟨d⟩=0.35=cloudShape 幅度上限);
// exp 项是单散射 Beer, 两流 1/(1+τ/6) 是光学厚层的多次散射逃逸下限 (云滴 ω≈0.997,
// 光不被吸收而是散射穿出) — cov/den/thk 拉满 → τ≈258 → T̄≈0.023 ⇒ 天空几乎全黑;
// cov=0.29 → 缝隙主导 → gloom≈0.73 (只按被挡面积压暗, 不误杀缝隙天空)。
// 太阳在层**下方** (黄昏) → gloom=1, 地平辉带照常照亮云底与层下天空。
float cloudGloom() {
    float densGain = lerp(1.0, 4.0, smoothstep(0.5, 1.0, density));
    float tau = density * 0.023 * densGain * 0.35 * cloudThick;
    float covT = max(exp(-tau), 1.0 / (1.0 + tau / 6.0));
    float esc = lerp(1.0, covT, saturate(coverage));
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
        return (i.pos.x < 1.0) ? float4(c.gnd.b, c.haze.rgb) : float4(c.gloom, 0, 0, 0);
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
    // (#2873) dome 输出 = 「与光源无关的散射基」四分量 (合成端实时重光照):
    //   r = Σ w·beers(od)      直射标量基 (w=T_prev(1-dT), Σw = 1-T_final)
    //   g = Σ w·(1-sF)·ambMul  地面反弹基 (sF=高度混合因子)
    //   b = Σ w·sF·ambMul      天空环境基
    //   a = 1 - T              遮挡度 (语义与旧一致; 远距雾化衰减移到合成端)
    // atmoSun/ambS/atmoGnd/phase/haze 每 texel 恒定 → 提出求和号后严格等价
    float Dacc = 0.0, Gacc = 0.0, Vacc = 0.0;
    float T = 1.0;
    float band = 0.0;   // 本采样点笔迹占据度 (圆剖面)

    // 采样核 mip — 均匀步距对应恒定预滤波级 (基础 texel 97.66m, detail 域
    // cloudShape 内自动 +log2(6.25))。旧版按沿程增长的 dt 逐级加大 mip =
    // 侵蚀/形态尺度随距离系统性放大 = 贝壳状层叠纹的结构来源之一。
    float viewLod = skLodFor(dt);

    [loop] for (int s = 0; s < 256; s++) {
        if ((float)s >= nSteps || T < 0.02) break;
        float3 p = rd * t;
        // (#2795) 天气图每视步查询一次, 光 od 7 采样共享 (见 weatherAt)
        float4 wGrad;
        float wWb;
        weatherAt(p.xz, wGrad, wWb);
        float d = cloudShape(p, viewLod, rd.y * dt, band, wGrad, wWb);   // dy=步竖向位移
        if (d > 0.005) {
            // (#2870 风主令#14435: 生成云恢复 78aed96 效果) 撤 #14287 光od
            // 折算 (78aed96 无此折算, 生成材质浓度由 1/3 幅单独承担)
            float od = lightOpticalDepth(p, L, wGrad, wWb, 1.0, viewLod);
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
            // 太阳位于层底下方时的层下半球 (辉带/地面反照)。太阳高于层底 + 覆盖率
            // 拉满 → 0 → 无漫射源且直射被自身光程挡死 → 天空几乎全黑; 黄昏太阳在
            // 层下 → 仍有 0.6 份额 → 云底受照、天空保持正常橙色。
            float msIn = saturate((1.0 - saturate(coverage)) * 0.8
                                  + sunBelowLayer() * 0.6);
            float thick = saturate((od - od0) / 60.0) * msIn;   // 扩散直射份额 (需光源可用)
            float thickA = saturate((od - 2.5) / 25.0);         // 漫射穿透份额 (msIn 在消费端乘)
            // (#2873① 风主令#14501) 直射散射基 — Beer 透射 exp(-κ·od) 单调:
            // 云顶/薄缘 od≈0 → 受照最亮, 层底 od 大 → 最暗。旧 Beer·Powder
            // 曲线 2e^-od(1-e^-2od) 在 od→0 也归零 → optically-thin 的云顶全无
            // 直射 = 「暗部出现在云层上方」的另一半根因。κ=0.35 标定: od=0.5→0.84
            // / od=1→0.70 / od=3→0.35 / od=10→0.03 (薄缘亮、厚体暗的对比保留)。
            float beersT = max(exp(-od * 0.35), kMsSun * thick);
            // 环境光: 地面反弹→天空环境 按高度全域混合 (参考 L206);
            // 不乘 Beer (clayjohn v2 — 云底亮柔不剪影)
            float hf = saturate((p.y - cloudBase) / max(cloudThick, 1.0));
            // #2730: 笔迹像素受光不吃层底地面反弹 (旧下半黑桶根因之一) —
            // 至少按层中下部照明, 与 cloudThickness 无关 (风主令)
            if (band > 0.001) hf = max(hf, 0.45);
            // (#2873①② 根修) 光学厚层的漫射逃逸辐射 — 云滴单次散射反照率 ω≈0.997,
            // 光在层内**不被吸收而是多次散射**, 终将从层底逃逸 → 厚云底读作中灰
            // 而非黑 (旧地板 kMsAmb*thickA*(0.35+0.65leak)*msIn 在昼间仅 0.067,
            // 高日厚层整幅塌成均匀暗幕 = 「云不可见」)。现份额 0.75×msIn (缝隙/
            // 下层半球泄漏决定可用辐射) ×(0.5+0.5leak)。od≤2.5 (薄云) 逐位不变。
            float ambMul = max(0.05 + 0.95 * exp(-max(od - 2.5, 0.0) * 0.45),
                               kMsAmb * thickA * msIn * (0.5 + 0.5 * leak));
            float sF = smoothstep(0.0, 1.0, hf);   // 地面反弹↔天空环境混合因子
            // (#2873②) 低日层底的天光输运泄漏: 掠射直射进不了层底半球, 晨昏地平
            // 辉带经缝隙/多次散射横向铺到层底 → 层底不再只吃暗棕地照 (昼间 leak=0
            // 保持已验收混合不变)。
            sF = saturate(sF + 0.35 * thickA * leak * msIn);
            // ── 参考直译能量守恒 (L207-210): 每步散射=吸收比例(1-dt),
            // 密度只控 T 衰减; 相位只在直射项 (环境光无方向性) ──
            // (#2870 风主令#14435: 生成云恢复 78aed96 效果) 撤 #14287 视消光
            // 折算 (78aed96 全额消光, 生成材质浓度由 1/3 幅单独承担)
            float dT = exp(-d * extK * dt);
            float w = T * (1.0 - dT);   // 本步散射能量权重 (#2873: 与光源无关)
            Dacc += w * beersT;
            Gacc += w * (1.0 - sF) * ambMul;
            Vacc += w * sF * ambMul;
            T *= dT;
        }
        // 步进 (参考同构: 均匀 ss, 逐 texel 相位 ign 去行相干; ±18% 均值不变)
        t += dt * (0.82 + 0.36 * frac(ign * 7.31 + float(s) * 0.618034));
    }

    // (#2873) 远距大气透视 (雾化 + 遮挡衰减 + 视程消光) 在 ps_sky 合成端: 雾色取 live
    // 太阳/月亮辐射 (打包 haze 项), 视程透射 = skCloudTrans(distKm, turbidity),
    // distKm = t0/1000 (t0=cloudBase/rd.y, ≤farM) — march 端只出散射基与遮挡
    // (#2873 风主令#14506①a) 层整体遮蔽 (见 cloudGloom) 只作用于**环境两基** —
    // 层内样本的环境照明来自层顶以上天球, 被本层整体遮挡; 直射基 Dacc 的遮挡已由
    // lightOpticalDepth 逐样本沿程计入, 再乘 gloom 会双重计数。
    float gloom = cloudGloom();
    return float4(Dacc, Gacc * gloom, Vacc * gloom, 1.0 - T);
}
