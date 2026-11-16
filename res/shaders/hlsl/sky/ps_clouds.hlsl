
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
    float4 r11;  // xy=dome块偏移(像素), z=dome尺寸, w=快照冻结演化相位(已弃用) (#2100 dome架构)
    float4 r12;  // #2589 x=实时连续演化相位 morphLive (不随快照冻结, 逐帧积分)
                 // #2663 y=brushOn (云层轨迹交互开关: |滑条|>0 且天空激活)
                 // #2663 z=brushK=|滑条| 0-1 (二十二轮: 竖窗厚度∝滑条)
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
#define morphPhase    r11.w   // #2589 快照冻结演化相位 (分块一致性; 已弃用留填充)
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
float cloudShape(float3 p, float lod, float dy) {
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
    // 演化 (#9649→#2100→#2589 r2): 变形场双固定场crossfade — 历史: time线性
    // 平移=剪切无界累积拉斜; 闭环圆周平移(cos/sin, r1)=采样域平移, e=1时
    // 平移速度>风速 → 云飘向偏离风向且随相位转动 (风主#12266实测"飘向随
    // 机变化"), 快照冻结下平移跳变=阶梯感放大时尤甚 (r1被否根因)。r2:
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
    float4 grad = float4(0.02, 0.05, 0.09, 0.11) * wS
                + float4(0.02, 0.20, 0.48, 0.625) * wSC
                + float4(0.01, 0.0625, 0.78, 1.0) * wC;
    float g = smoothstep(grad.x, grad.y, hf) - smoothstep(grad.z, grad.w, hf);
    // #2663七轮: 早退仅限 brush 关 — 带体须在任意云型/晴空渲染 (stratus
    // 区 g 仅覆 hf 0.02-0.11, 种子高度 hf0.35 处 g=0 → 旧版带体消失);
    // brush 开时 g=0 区继续走链 (base 恒0, 只为带体地板)
    if (g <= 0.0 && brushOn <= 0.5) return 0.0;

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
    // 旧 thr=0.80-0.65·wcEff 是按已损坏纹理(平场0.108)标定的错误映射 —
    // 烘焙修复后 R=PW μ0.63/G μ0.71 (与 Python 模拟一致), 直接用参考式
    // #2100 [实验] 禁用硬门控: 真纹理的PW细胞自带聚类 (旧"弥散无团"是
    // 平场纹理无细胞所致), 掠射视线穿门控单元=瓦片伪影 (cloud_v14)
    // #2100 覆盖场宽幅化 (云团分立/蓝天隙根修): 参考weather.b实测 μ0.577
    // 全幅 [0.07,1.0] p25-p75 [0.49,0.68] — 空间巨变 = 大团密云区与晴空区
    // 分立。#2100 锐化低偏 ((v-0.30)×4.0: μ0.36 σ0.34, p25≈0.12 p75≈0.55,
    // ~14%纯晴区) — 旧 (v-0.19)×2.8 分布过窄 (p25≈0.32), cov0.45 时门限
    // 0.71 被 80%+ 采样点超过 = 全天灰毯无蓝天 ("和参考没关系"主形态差异;
    // 参考 cov0.2 门限 0.885 仅峰值区过 = 50% 蓝天); 尺度1.20 = 5km 单元
    float wb = saturate((skFbm2(wdq + 77.7, 2, 2.5, 0.55) - 0.30) * 4.0);
    // #2100 覆盖率语义 (风主: cov拉满有明显空洞): wb 低谷区 (fbm→0) 使
    // wc=1·0=0 → remap 门限=1 → base=0 = 空洞。cov² 渐进满铺: cov=1 时
    // wb≡1 无洞, cov0.3(默认) 仅 9% 偏移 = 低覆盖观感不变
    wb = lerp(wb, 1.0, saturate(coverage) * saturate(coverage));
    float wc = saturate(coverage) * wb;
    float bandFloor = 0.0;   // #2663七轮 带体密度地板 (侵蚀链后合成=恒连续)
    // ── #2663 云层轨迹交互: 覆盖率 wc 直接调制 ──
    // 生成: 轨迹处等效覆盖率地板抬升 (云带突破滑条低覆盖生成, 结构仍走
    // 3D噪声/remap = 自然云带而非实心块); 驱散: 覆盖压制 (累积=1 全穿洞)。
    // 采样于 march 时刻 (live, 同 morphLive 先例) — dome 分块间差异由合成端
    // crossfade 平滑; 固定世界绝对 XZ → 鼠标持续指向处持续作用 (画笔语义)。
    // 视/光 march 同一 cloudShape → 驱散孔洞的光照穿透一致。
    if (brushOn > 0.5) {
        float2 tuv = (p.xz + 40960.0) * (1.0 / 81920.0);
        // 域外缘 2.5km 平滑归零 (CLAMP 会把边缘 texel 无限外推 = 航迹
        // 被直线条带延长到雾界的隐患)
        float2 ef = smoothstep(0.0, 0.03, tuv)
                  * (1.0 - smoothstep(0.97, 1.0, tuv));
        float2 tr = trailT.SampleLevel(sampTrail, tuv, 0).rg * (ef.x * ef.y);
        // #2663三轮: 注入 wc 不做噪声调制 (二轮 modn 门限=带体分段根因已撤)
        // #2663五轮: 带密度受云密度参数控制 (×density)
        // #2663六轮: 竖向 vBand = g包络 ∩ 层内下层软窗 (hf 0.28-0.52 渐零)
        //   — 注入云恒不高于自然云厚度且跨云型连续, 拒绝全层高墙
        // #2663七轮 (放大镜实锤): vBand 与自然云型 g 解耦 — 带体自有竖向
        // 剖面 (hf 0.16→0.26 渐入 / 0.42→0.55 渐出, 中心≈hf_seed 0.35=
        // altMid 注入高度): 晴空/stratus/cumulus 任意云型恒连续薄层
        // (~0.6km 厚, 拒绝全层高墙); 自然云区带体与云共存融合
        // #2663七轮: vBand 与自然云型 g 解耦; 自然云区带体与云共存融合
        // #2663十轮: 种子面在层上部 0.62 (amb=天空环境亮色/向光 od 短/
        // beersT 亮环 = 白色航迹观感; 层底注入=地面反弹暗块根因)
        // #2663十四轮 (风主令): 竖向剖面=**固定米数窄窗** — 恒"线状"种子,
        // 与云厚度无关; 水平半径由场输运长到目标 L, 竖向恒细 = 不规则
        // 棒状云带 (噪声 n 调制=不规则)
        // #2663十六轮: 下限 250m — 薄带点采样 < march 步距竖向分量 (44~
        // 264m) = 逐射线量化断裂根因 (w2_22-40-35.png)
        // #2663二十二轮 (风主令: 滑条0.01应细到几乎不可见): 竖窗厚度与
        // |滑条|成正比 (1.0→250-320m 与旧版一致, 0.01→下限 8m 细线), 且
        // 点采样窗改为**步距区间重叠积分** duty=ov/max(|dy|,2·vHalfM):
        // 步区间 [p.y, p.y+dy] 与竖窗 [y0±vHalfM] 的重叠/分母 = 积分守恒
        // — 薄带在任意步距下贡献恒连续 (十六轮被迫抬下限 250m 的混叠
        // 断裂根除, 下限降到 8m), 且大步距(远场)自动变淡 = 远处细带更淡
        float vHalfM = max(clamp(cloudThick * 0.04, 250.0, 320.0)
                           * brushK, 8.0);
        float y0 = cloudBase + 0.62 * cloudThick;
        float ov = max(0.0, min(max(p.y, p.y + dy), y0 + vHalfM)
                          - max(min(p.y, p.y + dy), y0 - vHalfM));
        float vBand = ov / max(abs(dy), 2.0 * vHalfM);
        // #2663十五轮 (风主令#12604): 带体密度与云密度**正相关**
        // (0.3 地板 + 0.7·density — 低密度=细纱仍可见, 高密度=浓白;
        // 旧纯 ×density 在 0.05 时 <0.005 早退阈值 = 带消失根因)
        // #2673 (Stage1): 羽化加宽后单次划过核内累积均值 0.85→~0.55, 增益
        // 1.6→2.0 补偿 (重复划线仍饱和 1.0; 细带同幅同寿命语义不变)
        float trNet = min(1.0, tr.r * 2.0);
        float densK = 0.3 + 0.7 * density;
        // #2676: 湍流纹理职责回归场端 ③b (ps_cloud_trail 恢复十六轮随动
        // 值噪声 320m/110m) — 此处带体恒幅。二十轮误用 3D PW worley n 调制
        // (0.35+0.65n): 1-3km 细胞印在百米级带 = 洋葱圈纹, 且 n 属云介质
        // 坐标 = 准静态印花不随带生消漂移, 已撤
        bandFloor = trNet * 0.32 * densK * (1.0 - tr.g) * vBand;
        wc = max(wc, trNet * 0.32 * densK * vBand);
        wc *= 1.0 - tr.g;
    }
    base = skRemap(base * g, 1.0 - wc, 1.0, 0.0, 1.0);
    // #2100 覆盖率≠密度 (风主: 提高覆盖率不应该提高密度): 旧 base·wc 使
    // cov→1 局地密度→饱和 (厚重/黑)。密度幅度封顶 0.35, 填充由 remap
    // 门限承担 — cov 高只加填充区域, 不加单点厚度
    base *= min(wc, 0.35);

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
    det = lerp(det, 1.0 - det, saturate(hf * 4.0));
    // #2100 detFade 0.4地板+40km衰减: 旧 1-len/25000 使可见地平带(10-30km)
    // 细节侵蚀≈0 = 光滑透镜blob; 16F纹理+dome1152²下保留40%细节不闪
    // (步距抗混叠已由 mip 预滤波承担, 此处只保留幅度距离衰减)
    float detFade = max(0.4, saturate(1.0 - length(p) / 40000.0));
    // 侵蚀强度: 参考 hfbm·0.4·hf 满额; detailAmp滑条 0.75~1.75 增益带
    // (风主观值0.09 → ×0.84 ≈ 参考强度; 旧0.6~1.2带在0.09处仅0.65过弱)
    base = skRemap(base, det * 0.4 * hf
                        * lerp(0.75, 1.75, saturate(detailAmp)) * detFade,
                   1.0, 0.0, 1.0);

    // #2663七轮 带体密度地板 (侵蚀链后): trNet·vBand·density — 航迹芯恒
    // 连续实体 (噪声低谷/det侵蚀不再切成片状); 密度滑条控制浓度; 场的扩散
    // 梯度=边缘羽化。真实 contrail 本为平滑连续条带, 无蜂窝破碎。
    base = max(base, bandFloor);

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
float lightOpticalDepth(float3 p, float3 L, float yIn, float yOut) {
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
        // (#2727) 空区跳步: sp.y 出 union slab → cloudShape≡0 (免全链);
        // kRV 竖向扰动 ≤0.946·i·ls < 5ls 余量 — L.y 单调远离时余步
        // 不回带内 (≥yOut+0.27ls) → break, 仅扰动越界 → 跳过此步
        if (sp.y > yOut + 5.0 * ls) { if (L.y >= 0.0) break; continue; }
        if (sp.y < yIn - 5.0 * ls)  { if (L.y <= 0.0) break; continue; }
        cd += cloudShape(sp, 0.0, L.y * ls);     // 光od: ls=thick/64≤34m 基础mip0
    }
    // 远采样 (参考 L195: 18·lss 单点, 密度 pow 高度衰减)
    float3 dp = p + L * (ls * 18.0);
    if (dp.y > yIn && dp.y < yOut) {   // 带外 cloudShape=0, pow(0,·)=0 → 等价跳过
        float dhf = saturate((dp.y - cloudBase) / max(cloudThick, 1.0));
        cd += pow(cloudShape(dp, 0.0, L.y * ls * 18.0), (1.0 - dhf) * 0.8 + 0.5);
    }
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
    if (rd.y < 0.015) return float4(0, 0, 0, 0);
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

    // (#2727) 空区跳步 (数学等价): cloudShape 非零区 = g带 ∪ trail 竖窗
    // (g 带外 g=0 → remap 链归零 = 0; trail 窗 [y0±vHalfM] 外 vBand=0 —
    // 窗公式同 cloudShape 注入段; brushOn≤0.5 时仅 g 带)。dome 半球
    // rd.y≥0 → p.y=rd.y·t 沿 t 单调不减 → slab 外步免全链采样 (旧: 空区
    // 跑满 96 步全链 = 每块成本随云密度爬升源), 出带即 break。t/dt/s
    // 计数与步进表完全不变 → 带内采样点分布严格不变 (视觉零变化)
    float vHalfSlab = max(clamp(cloudThick * 0.04, 250.0, 320.0)
                          * brushK, 8.0);
    float yTrailC = cloudBase + 0.62 * cloudThick;
    float yIn = min(cloudBase, yTrailC - vHalfSlab);
    float yOut = max(cloudBase + cloudThick, yTrailC + vHalfSlab);
    // (#2727帧率) 向光 od 距离缓存状态 (每 150m 重算, 见 march 循环)
    float od = 0.0, odT = -1e30;

    [loop] for (int s = 0; s < 96; s++) {
        if ((float)s >= nSteps || T < 0.02) break;
        float3 p = rd * t;
        // 步距→mip (层纹根修 #风主 S4 实锤): 基础 texel=12500/128=97.7m,
        // texel≥1.4·dt 安全余量 (dt=44m→mip0 / 264m→1.91 → texel 366m);
        // detail 域 cloudShape 内部自动 +1.907。等效于 S4 的 88m 小步距
        // 过采样效果, 但步距/覆盖不变 (云厚度感不变), 性能零变化。
        float mip = max(0.0, log2(dt * 1.4 / 97.66));
        float dyS = rd.y * dt;                     // 步竖向位移 (vBand 积分区间)
        float yLo = min(p.y, p.y + dyS);
        float yHi = max(p.y, p.y + dyS);
        if (yHi > yIn && yLo < yOut) {             // 步区间与 union slab 相交
            float d = cloudShape(p, mip, dyS);     // 二十二轮: dy=步竖向位移
            if (d > 0.005) {
                // (#2727帧率) 向光 od 沿 ray 距离缓存: 相邻视步 (88m) 间
                // lightOpticalDepth 变化平滑 (光路 6×34m 粗粒度积分), 每
                // 150m 重算一次 = 向光成本约减半; 云缘 od 空间梯度主频
                // ~300m, 150m 采样误差低于 88m 视步量化 (视觉不可辨)
                if (t - odT > 150.0) {
                    od = lightOpticalDepth(p, L, yIn, yOut);
                    odT = t;
                }
                // ── 参考直译 (clayjohn v2 L201-204): 双 Beer·Powder 联合
                // (无 1.45 增益) — 薄缘 od<1 亮环 0.47~0.77 / 云体 od>3 →0.1
                // = 锐利明暗对比 (立体感主源) ──
                float beersT = 2.0 * exp(-od) * (1.0 - exp(-od * 2.0));
                // 环境光: 地面反弹→天空环境 按高度全域混合 (参考 L206);
                // 不乘 Beer (clayjohn v2 — 云底亮柔不剪影)
                float hf = saturate((p.y - cloudBase) / max(cloudThick, 1.0));
                float3 amb = lerp(atmoGnd, ambS, smoothstep(0.0, 1.0, hf));
                // ── 参考直译能量守恒 (L207-210): 每步散射=吸收比例(1-dt),
                // 密度只控 T 衰减; 相位只在直射项 (环境光无方向性) ──
                float dT = exp(-d * extK * dt);
                Lacc += T * (amb + beersT * atmoSun * phase + cloudFlash) * (1.0 - dT);
                T *= dT;
            }
        }
        // 单调出带 (rd.y≥0): 此步 yLo=p.y>yOut → 区间恒在 slab 外,
        // 余步贡献恒 0 → break (步进表此时已无意义, 采样点全在带外)
        if (p.y > yOut) break;
        // 进带无望 (rd.y>0): 剩余步 (dt 只增不减, 步距均值≥0.82·dt) 全走
        // 也爬升不到 yIn → 余步恒空转 → break (0.8 系数低估剩余距离,
        // 宁可少 break 不误 break = 无视觉风险)
        if (rd.y > 1e-4 && (yIn - p.y) > rd.y * dt * (96.0 - (float)s) * 0.8)
            break;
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
