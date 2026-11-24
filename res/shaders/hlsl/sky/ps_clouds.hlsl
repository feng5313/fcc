
// ============================================================================
// ps_clouds.hlsl — 体积云 Raymarch (半/低分辨率通道)
//
// 输出 RT (RGBA16F): rgb = 累积散射辐射 L (线性, 含云后天空透过率),
//                    a   = 遮挡度 (1 - 透射率 T)。合成式: C = skyBase*T + L。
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

// #2663 云层轨迹交互场 (世界XZ 累积场, dx11_sky ping-pong 更新):
// R=生成累积(航迹云带) [0,1] / G=驱散累积(条带空洞) [0,1]; 域 ±40.96km
// (farKm=40 上限); 场自身随风平流粘滞云介质 (更新pass内位移, 此处绝对
// 采样) = 喷气航迹语义; τ 衰减+扩散加宽自然消散/愈合。
Texture2D trailT : register(t8);
Texture2D trailRadT : register(t9);  // #2730 笔迹半径记录场 (米) — 粗细随沉积时滑条, 不随当前滑条/Shift
SamplerState sampTrail : register(s0);   // drawQuadSub s0=LINEAR CLAMP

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
};
#define trailAabb r13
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
#define brushK        r12.z   // #2663二十二轮 |滑条| 0-1 (竖窗厚度缩放)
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
    // 云型场: cloudType 0=STRATUS 扁层云 / 0.5=STRATOCUMULUS / 1=CUMULUS
    // 高塔 — #2100 参考weather.bmp R通道实测 [0.59,0.91]μ0.748 (窄幅, 无
    // stratus) → 本场从ALU fbm重映射到同窄幅: 消除stratus梯度水平条纹
    // #2100 参考weather纹理特征尺度 2-6km → 场单元 5km (视野内多团块/晴隙并存)
    float wType = skFbm2(wdq + 3.3, 2, 2.5, 0.55);
    float cloudType = saturate(0.59 + (wType - 0.25) * 1.2);
    float wS = 1.0 - saturate(cloudType * 2.0);
    float wSC = saturate(1.0 - abs(cloudType - 0.5) * 2.0);
    float wC = saturate(cloudType - 0.5) * 2.0;
    grad = float4(0.02, 0.05, 0.09, 0.11) * wS
         + float4(0.02, 0.20, 0.48, 0.625) * wSC
         + float4(0.01, 0.0625, 0.78, 1.0) * wC;
    // 覆盖场 (#2100 参考直译 + 覆盖率语义; wb 语义原样, coverage CB 注入)
    wb = saturate((skFbm2(wdq + 77.7, 2, 2.5, 0.55) - 0.30) * 4.0);
    wb = lerp(wb, 1.0, saturate(coverage) * saturate(coverage));
}

// ----------------------------------------------------------------------------
// 云密度场 — #2100 参考直译 (clayjohn v2 clouds.glsl density() L109-137):
// 基础形状自侵蚀 → 云型高度梯度 → coverage 直乘 → 小尺度侵蚀+高度反转
// → 高度 pow。coverage 低 = 真稀疏 (直乘, 非阈值); density = 消光标度
// (extK 链, 风主认可光影版语义)
// lod = 基础域 mip 级 (层纹根修 #风主 S4 实锤步距拍频): march 步距 44~
// 264m vs 纹理 texel 基础 97.7m/detail 26m 欠采样 → 步进×worley 格线周期
// (1042m)+detail 高频拍频 = 层纹 (S4: dtCap 固定 88m 有改善)。预滤波 mip
// 链 + 按步距选 mip = 任意步距等效过采样 (88m 小步距的无层纹效果, 但步距
// /覆盖不变 → 云厚度感不变, 性能零变化); detail 域 (qd=q·1.8, 频率×3.75)
// 自动 +log2(3.75)=1.907 级。光 od (ls=thick/64≤34m) 基础 mip0。
// band = 笔迹圆剖面的占据度 (0=无笔迹); rhoV/rhoH 归一距离供自身高度因子
// (#2795) grad/wb = 调用方传入的天气图 (视点查询值, 光 od 共享复用)
float cloudShape(float3 p, float lod, float dy, out float band,
                 float4 grad, float wb) {
    float hf = saturate((p.y - cloudBase) / max(cloudThick, 1.0));
    float rho = 2.0;   // 笔迹圆截面归一距离 (天然像素不用)

    // 风偏移: 采样域取 -wind → 云团沿 +windVec 漂移 (与雨/浪同向)。
    // #2100 风速标度统一: march ×1.0 = 合成端 advection ×1.0 (零跳变)
    float3 q = p - float3(windVec.x, 0.0, windVec.y) * time;
    q *= 1.0 / 6000.0;
    // 3D 纹理域: 128³ = 12.5km (q 单位 6km → ×0.48 = 1 周期/12.5km)
    float3 nq = q * 0.48;

    float g = smoothstep(grad.x, grad.y, hf) - smoothstep(grad.z, grad.w, hf);

    // ── #2663/#2731 云交互笔迹 = 天然云链的体积足迹 (同一流程, 无带体特殊化) ──
    // 笔迹只提供**足迹占据度** (管剖面 skTrailTube: 管底缘=视线与云层体积首交点
    // → 屏幕下缘贴住鼠标指向处, 向上穿层顶延伸; 固定世界半径只随 |云交互|) 与
    // **等效覆盖率抬升**; 噪声团簇/detail 侵蚀/hf 受光梯度/银边/雾化全走天然云链
    float bandMask = 0.0;
    float trHole = 0.0;
    // (#13762) 域剔除: AABB 外 trail 场恒 0 → bandMask/trHole 必 0, rho 不被
    // 消费 — 跳过 2×采样与管几何 ALU 与域内路径数学等价 (AABB ⊇ 场非零域,
    // stamp 时按 6×lM+512m 保守扩展)
    if (brushOn > 0.5 &&
        p.x > trailAabb.x && p.x < trailAabb.y &&
        p.z > trailAabb.z && p.z < trailAabb.w) {
        float2 tuv = (p.xz + float2(trailOffX, trailOffY) + 40960.0)
                   * (1.0 / 81920.0);
        float2 ef = smoothstep(0.0, 0.03, tuv)
                  * (1.0 - smoothstep(0.97, 1.0, tuv));
        float4 tr = trailT.SampleLevel(sampTrail, tuv, 0) * (ef.x * ef.y);
        // #2730 (风主令: Shift 时已生成带体不得变厚): 半径读**沉积时记录** (米),
        // 不用当前滑条/Shift 生效值 brushK
        // #2762 rad.g/b = 带体空洞幅/年龄 (层中驱散盘, 与带体同心 — 带体
        // 擦除精确对齐鼠标; 主场 tr.g 在层底只削普通云 #13370)
        float4 trR = trailRadT.SampleLevel(sampTrail, tuv, 0);
        float rWorld = max(trR.r, 8.0);
        float rhoV = skTrailTubeRho(p, cloudBase, cloudThick, farKm * 950.0, rWorld);
        // 圆截面: 水平归一距离取自场核径向衰减 (核心=0 → 壁=1), 与竖向取 max
        rho = sqrt(rhoV * rhoV + (1.0 - min(1.0, tr.r)) * (1.0 - min(1.0, tr.r)));
        bandMask = min(1.0, tr.r * 2.0) * (1.0 - smoothstep(0.45, 1.0, rho));
        // (#13769风主令: 生成云块状不可接受) trail场40m/texel的覆盖格子
        // 在带体上呈现块状拼接 — 3D噪声(基础形状同纹理不同频)调制打散:
        // 均值≈0.98 (0.7~1.25, 高值侧截断), 格子边界→絮状过渡; 噪声冻结
        // 于结构域q(风移一致) → 与带体同步演化不闪烁
        float bmN = cloudNoiseT.SampleLevel(sampCN, nq * 2.9 + 31.0, lod).b;
        bandMask *= saturate(0.7 + 0.55 * bmN);
        // 带体空洞只削比空洞**更旧**的带体材质 (rad.b=空洞年龄 / tr.b=生成年龄,
        // 同一年龄序语义 #13326; 空洞之后重划的新笔迹不被残留 G 逐帧吃掉)
        bandMask *= 1.0 - trR.g * saturate(tr.b - trR.b);
        // 普通云空洞 (层底盘): 全高柱削天然云 — 屏幕下缘贴住鼠标 (#13370)
        trHole = tr.g;
    }
    band = bandMask;
    // #2730 (风主令: 带体不得与云厚强相关): 笔迹像素的高度因子用**自身圆剖面**
    // (中心 0.5=致密, 壁 1=絮散), 不吃天然层 hf=(p.y-cloudBase)/cloudThick →
    // 侵蚀强度/密度 pow/受光不再随 cloudThickness 漂移
    float hfE = bandMask > 0.001 ? clamp(0.5 - 0.35 * rho, 0.0, 1.0) : hf;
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
    // #2730 (风主令: 笔迹带体密度 = 普通云密度的 1/3): 幅度仍走天然链 min(wc,0.35),
    // 笔迹处乘 1/3 → 消光/自阴影同比例减淡, 且整体仍 ∝ density 滑条
    base *= min(wc, 0.35) * (bandMask > 0.0 ? (1.0 / 3.0) : 1.0);

    // ── detail 侵蚀 (#2100 参考small_scale同构) ──
    // #2100 R通道入detail fbm (参考 worlnoise.bmp R=PW花椰菜参与 hfbm=
    // r·0.625+g·0.25+b·0.125) — 旧GBA纯worley=直裂隙无胞状 = "胶体"主因
    // #2100五轮 (风主: 边缘"过于细碎"): 域频率 2.88→1.8 (+60% 特征尺度,
    // 碎块更大更整) + 垂直上升流 8→2.4 m/s (演化再×0.3) + churn 保留
    float3 qd = q * 1.8;
    qd.y -= time * 2.4 / 12500.0 * 1.8;
    // #2589 r2: detail域采样坐标固定 — 旧闭环平移(半径0.3×2倍速)与结构域
    // 同病: 侵蚀形态带平移分量(斜向拉丝源)+快照跳变; 上升流(上式)保留
    // 演化变化感, 形态演化由morph域统一承担
    float4 dT = cloudNoiseT.SampleLevel(sampCN, qd, lod + 1.907);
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

// 向光光学深度 (Beer 定律输入)
// #9750 十五轮D 立体感根修 (clayjohn v2 clouds.glsl 同构): 旧 ls=层厚·0.28
// → 6 步总程 1.68×层厚, 采样全部穿出云层的空白/远云区 → 层内所有点的 od
// 近似同值 (实测 od·σ≈3.3 均匀) → beers 链饱和 → 光照只剩均匀环境项 =
// "白天 6~18 点云只会整体亮度变化、无光影立体感"根因。
// 现 ls=层厚·0.09 (6 步=0.54×层厚, 全部在层内) → od 随采样路径在层内的
// 位置真实变化 (顶部薄/底部厚) = 顶亮底暗的空间梯度; 远采样 8×ls 承担
// 大尺度云柱自阴影 (低频明暗分异)。采样次数不变 = 性能零变化。
// (#2795) grad/wb=视点天气图传入共享 (光程数百 m << 5km 天气特征尺度)
float lightOpticalDepth(float3 p, float3 L, float4 grad, float wb) {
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
    float odBand = 0.0;   // cloudShape out (光od不需笔迹占据度)
    [loop] for (int i = 0; i < 6; i++) {
        if (i >= (int)lightSteps) break;
        sp += L * ls + kRV[i] * ls * (float)i;   // 锥形扩散 (参考同式)
        cd += cloudShape(sp, 0.0, L.y * ls, odBand, grad, wb);  // 光od: ls=thick/64≤34m 基础mip0
    }
    // 远采样 (参考 L195: 18·lss 单点, 密度 pow 高度衰减)
    float3 dp = p + L * (ls * 18.0);
    float dhf = saturate((dp.y - cloudBase) / max(cloudThick, 1.0));
    cd += pow(cloudShape(dp, 0.0, L.y * ls * 18.0, odBand, grad, wb),
              (1.0 - dhf) * 0.8 + 0.5);
    // #2100 光od ×3 (0.2→0.6): 掠射相机视路(10-30km)>>光路(~0.5×层厚),
    // 视od饱和而光odS仅~0.8 → 云面明暗无对比=实心胶体主因; ×3 后
    // odS 2~3 (核心暗/薄缘亮) = 表面立体读向 (参考仰视相机无此不对称)
    // #2100 光od与视od同标度 (物理一致): 视 extK 0.20→0.023 重标定后
    // 保持 9:1 掠射补偿比例不变 (0.60→0.069); 高端 densGain 同步 (浓云深影)
    return density * 0.069 * lerp(1.0, 4.0, smoothstep(0.5, 1.0, density))
         * cd * ls * 3.0;
}

// HG 相位原式 (参考 clouds.glsl L72-75 未归一, k=1/4π; skPhaseHG 为
// ×4π 归一版供他处 — 直译参考光照链必须用本原式, 量级才与参考一致)
float skHG(float cosT, float g) {
    return 0.0795775 * (1.0 - g * g)
         / pow(1.0 + g * g - 2.0 * g * cosT, 1.5);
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

    // ── 光照三色 — 参考直译 (clayjohn v2 clouds.glsl L163-167): 全部取自
    // 天空模型采样, 与背景天空物理一致 (无白偏/elevK/加性橙/魔法常数) ──
    // sunUp 宽过渡 (-0.14→0.04): 切换点附近太阳贡献已≈0 (气团透射自然
    // 衰减), 云层海拔高 — 日落后仍受照 ~10° (#9625)
    float sunUp = smoothstep(-0.14, 0.04, sunDir.y);
    float3 L = (sunUp > 0.5) ? sunDir : moonDir;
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
    float3 ambS = skSkyRadiance(float3(0.7071, 0.7071, 0.0), sunDir, turbidity,
                                moonI, moonColor) * 1.8;
    ambS = lerp(ambS, float3(length(ambS), length(ambS), length(ambS)), 0.5);
    // 地面反弹 — #2100 参考直译 (L166-167): LUT(down45°)×5×0.05=×0.25 混
    // 暗棕 ground_color(0.27,0.19,0.03); 参考 LUT 下半球=地面方向暗辐射。
    // 旧 ×1.30 权重 × skSkyRadiance 下半球地平亮色收敛 = 云底亮蓝灰
    // (顶:底≈1.5:1) vs 参考云底暗棕 (4:1+) = 无底部阴影无体积感
    static const float3 kGndAlbedo = float3(0.27, 0.19, 0.03);
    // 地面反弹 — 物理辐射 ×0.45 (旧×0.25在旧膨胀辐射上, 实测地平线方向亮度比≈1.8
    // 同源补偿); 混暗棕 ground albedo → 云底阴影层次保留
    float3 gndS = skSkyRadiance(float3(0.7071, -0.7071, 0.0), sunDir, turbidity,
                                moonI, moonColor) * 0.45;
    float3 atmoGnd = lerp(gndS, kGndAlbedo * length(gndS), 0.5);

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
    // #风主指令(04:19): 大步距不可接受, 改回小步距 — S4 精确配置(dtCap
    // 固定 88m, 唯一被风主确认"有改善")+步数预算拉高补偿覆盖(S4 的厚度
    // 缩水根因: 96步×88m=8.4km < 22km 掠射): steps×3 High 216步×88m=
    // 19km+远端distFade雾化遮盖; 固定88m同时解除层纹与thickness耦合
    float nSteps = clamp(steps * 3.0, 36.0, 256.0);
    float dt = max(5.0, cloudThick * 0.02);
    float dtCap = 88.0;
    // #2730 统一流程根源修 (风主令: 「云厚度大时严格饼状、上下毫无变化」):
    // 旧循环硬上限 96 步 + dtCap 88 → 最多走 ~7.7km, 厚层在中低仰角的跨层弧长
    // (cloudBase..+thick)/rd.y 达 10-25km → march 只采到层底一段 = 饼状切片。
    // 现按实际区间推导步距并给足迭代预算 (上限 256) → 全层被走完;
    // dt ≤ span/256 ≈ 93m → mip ≤ 0.4, 基础噪声形态不被预滤波抹平 = 上下/沿程
    // 疏密真实变化; 天然云与笔迹同一条链, 无特殊分支; 不透明处 T<0.02 早退控成本。
    float spanM = min(t1, farM) - t0;
    if (spanM > 0.0f) {
        dt = max(dt, spanM / min(nSteps, 256.0));
        dtCap = max(dtCap, dt);
    }
    // #2100 横条纹→颗粒演进: ①白噪 hash 加 rd.y 维 (行去相关) 根治横带,
    // 但逐 texel 白噪 = dome 分辨率积分颗粒; ②现改**平滑值噪声场** (duv·56,
    // 相关长度 ~12 texel, C¹ 双线性) — 相位连续无周期性 = 横带不复发,
    // 相邻 texel 积分噪声相关 = 颗粒软化。⚠️ 无逐快照种子: 种子交错使边缘
    // 积分噪声每周期翻动 = 风主"边缘快速细碎跳变"; march 逐 texel 确定性
    // → 快照间边缘像素级稳定, crossfade 残差仅真实演化
    float ign = skNoise2(duv * 56.0);
    float t = t0 + dt * ign * 1.5;

    float cosT = dot(rd, L);
    // 参考三叶 max 相位 (L158-160 原式, HG 未归一 — 前向峰值 0.8):
    // max(HG(0.6), HG(0.4-1.4·光源仰角), HG(-0.2)) — 太阳高时中/后向叶
    // 主导 = 逆光云缘发光/向阳面亮, 太阳低时前向叶主导 = 晨昏金边
    float gMid = clamp(0.4 - 1.4 * L.y, -0.95, 0.95);
    float phase = max(max(skHG(cosT, 0.6), skHG(cosT, gMid)),
                      skHG(cosT, -0.2));
    // 银边 (#风主: 太阳在云后, 除云边圣光外云要有亮边) — 独立强前向
    // 窄叶 (g=0.92, 峰 ~24 vs 三叶 0.8, ~8° 半宽 = 贴云轮廓亮线而非
    // 区域渐变): 只在光源方向附近的云缘薄壳生效, 位置/强度由太阳方位
    // (tod/azimuth 动态)+云形态(dome 实时)共同决定; 与三叶相加 (侧/背
    // 光观感不变), beersT 薄缘亮环 (od<1) 联动 = 云缝边缘银线;
    // 夜间 L=moonDir 自动变月光云缘; dome RGBA16F HDR 无 clip
    // #2524 晨昏金边增强 (风主: 金边不够明显): 太阳越低银边叶越强
    // (×1→×4.5, duskRim 与直射色同因子); 与 skSunTransmit+atmoT 橙红
    // 饱和化同链 = 低角度直射云缘呈更亮的橙红金边 (夜间 duskRim→0
    // 月光云缘回落 ×1)
    phase += skHG(cosT, 0.92) * (1.0 + 3.5 * duskRim);

    // 云内闪电照亮 (#9656-D/二轮): 闪点为中心高斯晕, 只照亮云体(乘d)并受
    // 累积透射T自遮挡 — 云层内部区域闪亮而非全屏白闪
    // #10323 闪电同步 (风主令): 本 pass 是分块快照渲染 (s_snap 冻结, 4-8块/帧,
    // 全 dome 一周期 ~0.5s), 用冻结的 cflashI/闪点打光 = 天空比水面/图片晚亮且
    // 逐块"扫"过来; 闪照移到 ps_sky 合成端逐像素 live 施加, 此处归零防二次叠加
    float3 cloudFlash = 0.0;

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
    float band = 0.0;   // 本采样点笔迹占据度 (圆剖面)

    [loop] for (int s = 0; s < 256; s++) {
        if ((float)s >= nSteps || T < 0.02) break;
        float3 p = rd * t;
        // 步距→mip (层纹根修 #风主 S4 实锤): 基础 texel=12500/128=97.7m,
        // texel≥1.4·dt 安全余量 (dt=44m→mip0 / 264m→1.91 → texel 366m);
        // detail 域 cloudShape 内部自动 +1.907。等效于 S4 的 88m 小步距
        // 过采样效果, 但步距/覆盖不变 (云厚度感不变), 性能零变化。
        float mip = max(0.0, log2(dt * 1.4 / 97.66));
        // (#2795) 天气图每视步查询一次, 光 od 7 采样共享 (见 weatherAt)
        float4 wGrad;
        float wWb;
        weatherAt(p.xz, wGrad, wWb);
        float d = cloudShape(p, mip, rd.y * dt, band, wGrad, wWb);   // dy=步竖向位移
        if (d > 0.005) {
            float od = lightOpticalDepth(p, L, wGrad, wWb);
            // ── 参考直译 (clayjohn v2 L201-204): 双 Beer·Powder 联合
            // (无 1.45 增益) — 薄缘 od<1 亮环 0.47~0.77 / 云体 od>3 →0.1
            // = 锐利明暗对比 (立体感主源) ──
            float beersT = 2.0 * exp(-od) * (1.0 - exp(-od * 2.0));
            // 环境光: 地面反弹→天空环境 按高度全域混合 (参考 L206);
            // 不乘 Beer (clayjohn v2 — 云底亮柔不剪影)
            float hf = saturate((p.y - cloudBase) / max(cloudThick, 1.0));
            // #2730: 笔迹像素受光不吃层底地面反弹 (旧下半黑桶根因之一) —
            // 至少按层中下部照明, 与 cloudThickness 无关 (风主令)
            if (band > 0.001) hf = max(hf, 0.45);
            // #2840 暗部修复(风主令: 最暗部亮度减半): 深光区环境光消光 —
            // 满密度厚云阴影底=amb地板 0.07; odS≤2.5 (默认密度 od≤2.4) 零回归
            float ambMul = 0.07 + 0.93 * exp(-max(od - 2.5, 0.0) * 0.45);
            float3 amb = lerp(atmoGnd, ambS, smoothstep(0.0, 1.0, hf)) * ambMul;
            // ── 参考直译能量守恒 (L207-210): 每步散射=吸收比例(1-dt),
            // 密度只控 T 衰减; 相位只在直射项 (环境光无方向性) ──
            float dT = exp(-d * extK * dt);   // 消光与天然云同标度 (∝density) — 无笔迹增益
            Lacc += T * (amb + beersT * atmoSun * phase + cloudFlash) * (1.0 - dT);
            T *= dT;
        }
        // #9750 十五轮D二改: 完全确定步进 (t+=dt) 实测产生水平横条纹 —
        // 同一图像行 rd.y 相同 → 步长表相同 → 采样相位沿行相干 = 密度场
        // 条纹被半分辨率 RT 拉直成横带。恢复逐步变步长但用**静态** ign
        // (per-pixel 固定随机, 黄金比低差异序列去行相干), 均值仍=1.0,
        // 帧间完全稳定 (无 frameId → 不闪)
        // #2840 暗部修复(风主令: 最暗部亮度减半): 空气段(d≤0.005)不衰减T
        // 不贡献亮度, 却按常规步距消耗步数预算 → 低覆盖厚云长视线穿层未完
        // 成 → alpha不满 → 合成端天空基底按(1-cloudA)透出 = 阴影发灰蓝
        // (GPU归零实验实证占暗部能量~75%)。空气段×4加速跳步(落点有云即恢
        // 复正常步距, 自适应不跳过云体; 密度评估/光照/mip 全不变)
        float airK = (d <= 0.005) ? 4.0 : 1.0;
        t += dt * (0.82 + 0.36 * frac(ign * 7.31 + float(s) * 0.618034)) * airK;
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
