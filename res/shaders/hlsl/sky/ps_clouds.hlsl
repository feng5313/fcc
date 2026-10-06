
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

    // 风偏移 (xz): 采样域取 -wind → 云团沿 +windVec (面板风向) 漂移 —
    // 与雨/浪同向 (#9656三轮: 旧 +wind 使云团逆风移动, 与粒子风向相反)
    float3 q = p - float3(windVec.x, 0.0, windVec.y) * time * 4.0;
    q *= noiseScale;

    // 域扭曲: 低频形态场扭曲主 FBM 采样域 → 卷积状结构 (静态场;
    // 原时漂加速曾产生整体正弦扭动感, 已移除 #9656)
    float2 warp = float2(skFbm2(q.xz * 0.28 + time * 0.006, 3, 2.6, 0.55),
                         skFbm2(q.xz * 0.28 + 7.3 - time * 0.005, 3, 2.6, 0.55)) - 0.44;
    float3 wq = q + float3(warp.x, warp.y * 0.35, warp.y) * 2.4;

    // 内部演化 (#9649/#9656八轮四改): 形状场区域摆动 — 各云团独立生长/消亡
    // (延时摄影), 无方向平移。历史: 二改纯阈值摆动→云场孤岛化剪纸硬边;
    // 三改band随swing雾化(0.20+0.70|swing|)→带宽0.9把密度梯度压平=饼状
    // 平面感(风主实测"明显饼状结构"); 四改改回形状场摆动: thr与band恒定
    // (remap梯度陡=立体感核心), 区域相位场调制 shape 起伏穿门=生长/消亡,
    // 边缘随 detail 侵蚀自然絮化。v1/v2 区域场复用(零新增采样成本)。
    float shape = skFbm3(wq, 5, 2.42, 0.52);
    // #9656十一轮: 大尺度云图分异(雷火Cloud Map) — 超低频(0.06×, ~17km)
    // 场调制阈值: 天空有的区域大云团连片/有区域晴空云隙 =
    // 光影明暗分异的结构基础("只会整体亮度变化"根因=阈值全局恒定)
    // #9656十二轮: 幅度±0.18→±0.26(风主观感分异仍弱)
    float macro = skFbm2(q.xz * 0.06 + 31.7, 2, 2.5, 0.55);
    float thr = clamp(0.46 + (0.62 - saturate(coverage)) * 0.8
                      + (macro - 0.5) * 0.52, 0.05, 0.95);
    if (evolve > 0.01) {
        float ph = time * evolve * (5.0 / 60.0);
        float v1 = skFbm2(wq.xz * 0.90 + 17.0, 2, 2.7, 0.55);
        float v2 = skFbm2(wq.xz * 2.30 + 91.0, 2, 2.7, 0.55);
        float local = frac(ph + v1 * 1.05 + v2 * 0.42);
        float tt = 0.5 - 0.5 * cos(local * 6.2831853);   // 0→1→0 平滑乒乓
        // 八轮b: 摆幅收敛 ±0.28×0.5=±0.14 — 首版±0.30×v2高频调制实测云场
        // 碎裂成贴片(相邻区域相位差+v2高频让摆动空间尺度细碎=剪纸碎片);
        // 固定幅+区域错相(v1/v2在相位里) = 大云团整体缓慢生长消亡
        shape += (tt - 0.5) * 0.28;
    }
    float d = skRemap(shape, thr, thr + 0.20, 0.0, 1.0);
    d *= hp;
    if (d <= 0.004) return 0.0;

    // 细节侵蚀: 高频 FBM 消蚀边缘 (weathering, Guerrilla 式 remap) —
    // detailAmp 控制侵蚀量 (0=无, 1=标准, 2=絮状)
    // 八轮b(雷火Cloud Lut式高度分化): 侵蚀随高度增强 — 顶部絮状侵蚀+
    // 底部致密实体 = 积云垂直结构(饼状/均匀碎片的形态学根治)
    // #9737: 移除独立时间漂移(time*0.02) — 高频值噪声(5.3×3oct)的格点
    // 在时间轴漂移时, 边缘 remap 高梯度区帧间跳变 = "网纹状闪烁"根因;
    // detail 纹理已随云团漂移(wq 含 wind*time), 演化由 shape 摆动承担
    // #9750 十五轮D 网纹根治二: 侵蚀改**软调制** — 旧 skRemap(d, det·0.30, 1.0)
    // 在团块边缘 (d 小 + 梯度陡) 处把 5.3×高频值噪声直接映成近二值密度
    // = 网格/鳞片状花纹, 随半分辨率上采样+步进抖动逐帧翻转 = "边缘网纹闪烁"。
    // 现: ①侵蚀权重 (1-d) — 致密云体不受高频噪声影响, 只在边缘絮化;
    // ②幅度 0.30→0.18 ③remap 后与侵蚀前密度按权重 lerp (梯度连续, 无跳变)
    if (detailAmp > 0.01) {
        // #2100 颗粒/洋葱层根治 (参考 clayjohn L132-136 形态学对齐):
        // ① 双段频谱 detail (模拟参考三通道预烘 noise: r·0.625+g·0.25+b·0.125
        //    = 中频不断档) — 旧单序列 5.3×3oct 频谱断档: 低频环状等值线
        //    ("洋葱层") + 高频渣粒 ("颗粒感") 并存
        // ② 顶部反转 mix(det, 1-det, hf·4) (参考 L134 同式) — 云顶絮化
        // ③ **全替换 remap** (参考 L135: base=remap(base, hfbm·0.4·hf, 1),
        //    非 lerp 混合) — 侵蚀高频直接打断等值线; 权重随高度: 底部保形
        //    (致密云底) 顶部全蚀 (絮状云顶)
        float det = 0.625 * skFbm3(wq * 4.2, 2, 2.45, 0.55)
                  + 0.375 * skFbm3(wq * 9.4, 2, 2.45, 0.55);
        det = lerp(det, 1.0 - det, saturate(hf * 4.0));
        float dEro = skRemap(d, det * 0.42 * saturate(hf * 1.2) * detailAmp + 0.04,
                             1.0, 0.0, 1.0);
        d = lerp(d, dEro, saturate(0.25 + hf));
    }
    // 锐化: smoothstep 曲线 → 团块边缘清晰 (去雾感)
    // #9744 十五轮: 密度高度 pow (clayjohn pow(d,(1-hf)·0.8+0.5) 同式) —
    // 顶部指数<1 抬升低密度=絮状云顶, 底部指数>1 压低低密度=致密云底
    // (积云垂直形态学: 底实体顶絮化)
    d = saturate(d);
    d = pow(d, lerp(1.30, 0.55, hf));
    d = d * d * (3.0 - 2.0 * d);
    // #2100 风主认可光影版: 返回裸密度 — density 滑条语义=消光标度(extK),
    // 不再乘进 d (旧 ×density(0.38) 有效消光 0.017·d/m = 永不不透明白板)
    return d;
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
    // od 计入消光标度 density·0.13 (与 extK 同源)
    float ls = cloudThick / 64.0;
    float3 sp = p;
    [loop] for (int i = 0; i < 6; i++) {
        if (i >= (int)lightSteps) break;
        sp += L * ls + kRV[i] * ls * 0.40 * (float)i;   // 锥形扩散偏移
        od += cloudShape(sp) * ls * density * 0.13;
    }
    // 远采样: 整片云柱朝光侧的大尺度遮挡 (密度 pow 高度衰减 — 远处只算
    // 云柱主体, 边缘絮体不计); 距离 18·ls 同参考 L195
    float3 dp = p + L * (ls * 18.0);
    float dhf = saturate((dp.y - cloudBase) / max(cloudThick, 1.0));
    od += pow(cloudShape(dp), (1.0 - dhf) * 0.8 + 0.5) * ls * 2.0 * density * 0.13;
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
    // #2100 横条纹根除: 同图像行 rd.y 恒定 → 云层高度剖面扫描相同 → 行间
    // 亮度周期变化 = 横向洋葱层 (实测行谱 51 行峰从未消除)。抖动 hash 加入
    // rd.y 维 (·911 放大: 相邻行 rd.y 差~0.001 → hash 相位完全跳变) =
    // 行间采样序列彻底去相关; x 维保留列去相关
    float ign = skHash12(float2(rd.y * 911.7, i.pos.x * 0.7471));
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

    // 消光系数 (#9656五轮: 厚度自适应 σE=6/层厚 — 旧固定0.045/m 配 900m
    // 层厚=40 OD, 向光od全饱和(e^-34)→多散射octave全灭→光照只剩均匀环境
    // 项 = 平坦白纸剪影根因; 现 900m层≈6 OD → od在octave工作区间, 体积
    // 明暗/厚度滑条直接控制云体不透明感; 密度d为0~1归一化)
    // #9656九轮: 6→7 (饼状根治: 自阴影更深=厚云心暗薄缘亮)
    // #2100 风主认可光影版回放: 消光标度 extK=density·0.13 (参考语义:
    // density 滑条=消光标度 exp(-d·k·s), 旧版 d 内嵌×density(0.38) 使有效
    // 消光仅 0.017·d/m — 任何云都无法不透明 = 苍白半透明板, 实测对比
    // P95/P5 仅 1.16; 本版实测 1.63~1.70, 风主"光影有改善")
    float extK = density * 0.13;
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
            float odS = od * 3.0;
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
