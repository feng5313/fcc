
// ============================================================================
// ps_light.hlsl — 场景光照 pass (#2341)
// sceneLight (#9631 场景光照评分) 从 ps_sky 迁出为独立 pass:
// 旧实现光照在 ps_sky 内 + 天空合成 bbox scissor (95b4ae218) = 光照在
// scissor 边缘不连续 — 夜间天际线以下暗带 + bbox 底边水平台阶
// (风主令 #10974 "星空暗部溢出线框" 根因)。光照是场景渲染的组成部分,
// 图片内全域覆盖 (含天空/水面线框外), 不受天空合成 scissor 裁剪; ps_sky
// 纯天空合成, scene 直通已光照内容。
// #2364 风主令: 光照域 = 图片内部 (刚性 pixelToImageUV∈[0,1], 与 ps_sky
// 天空合成门控同源) — 图片外阴影边距带/桌面背景是观看环境, 不受图片内
// 世界昼夜光照影响 (旧全屏版误伤: 夜间阴影区同步压暗)。
// t0 = g_dx11.sceneTex (图片渲染原样); 输出写天空模块 scene RT。
// ============================================================================
#include "hlsl/common/sky_common.hlsl"

cbuffer CB : register(b0) {
    float4 r0;   // xy=imageCenter, zw=imageDisp
    float4 r1;   // xy=cosSin, z=horizonV, w=fovV
    float4 r2;   // x=aspect, y=time, z=exposure, w=edgeFade
    float4 r3;   // xyz=sunDir, w=sunDiskSize
    float4 r4;   // xyz=moonDir, w=moonIntensity
    float4 r5;   // xyz=sunColor, w=turbidity
    float4 r6;   // xyz=moonColor, w=moonPhase
    float4 r7;   // x=starIntensity, y=fogDensity, z=dayFactor, w=cloudOn
    float4 r8;  // xy=screenSize, z=cloudCoverage, w=遮挡层位掩码
    float4 r9;   // x=图片平均亮度CB fallback, y=光照影响强度, z=闪电亮度, w=保留
    float4 r10;  float4 r11;  float4 r12;     // 天球旋转矩阵
    float4 r13;  float4 r14;  float4 r15;  float4 r16;   // 行星0-3
    float4 r17;  float4 r18;                   // 云风/快照年龄
    float4 r19;  float4 r20;                   // 布料变形/闪核
    float4 r21;  float4 r22;                   // trail 裁剪盒/live 门控 (本 pass 未用)
    float4 r23;  // x=云合成裁剪 y=show云底 | z=#2873 场景云影强度 | w=#2873 层底视仰角tan
};
#define sunDir       r3.xyz
#define turbidity    r5.w
#define moonI        r4.w
#define cloudCov     r8.z
#define imgMeanLum   r9.x
#define lightInfl    r9.y
#define flashI       r9.z
#define exposure     r2.z
#define dayF         r7.z
#define cloudOn      r7.w
#define imageCenter  r0.xy
#define imageDisp    r0.zw
#define cosSin       r1.xy
// r17 (#2795 ps_light 专用复用, 与 ps_sky 的云风域各自 Map 写互不冲突):
// xyz=快路径光照系数 G=pow(lerp(1,k0,lightInfl),1/2.2) (CPU 预算), w=启用
// (1=白天 sat/con 恒等 → gamma 往返折叠为单乘, 数学精确等价; 0=夜间原链)
#define lightKG      r17.xyz
#define lightKGOn    r17.w
// r20.w (#2564): hdrOut 1=主RT线性光 — 与 ps_sky 共用 CB; 本 pass 用
// wrap 法(入口 pow1/2.2 解码显示域→原公式→出口 pow2.2 回线性), 公式零改动
#define hdrOut       r20.w
// (#2873 风主令#14446④) 场景云影强度 (weather.cloudShadow, 经 CBSky r23.z) —
// 旧 ps_light 只用 cloudCov>0.55 stormF 压暗, 密度/厚度对场景光照零影响
#define cloudShadowK r23.z
// r23.w (#15921) cloudTanB (层底视仰角 tan) 随 kSun/kAmb 低日释放门控一并移除
// — 遮挡与太阳仰角无关; CPU 端该槽写入保留 (无害, ps_light 不再消费)
// (#3139八轮b) r18 复用 (ps_sky 域 ageShow/agePrev/hoverCon/lineCon, 本 pass
// 原不消费): xy=太阳方向 advection 回查 oct uv / zw=天顶回查 uv (CPU 预算,
// 与主合成/sunCloudA 同口径) — 云影遮挡跨轮换连续, 旧直查 oct(sunDir)=dome
// 快照域=0.2s 周期明暗跳变根因
#define occSunUv r18.xy
#define occUpUv  r18.zw
// (#3139十轮b) r21 复用 (ps_sky 域 trailBox, 本 pass 原不消费): xy=太阳方向
// prev 域回查 uv / zw=天顶 prev 域回查 uv — 与主合成 crossfade 同口径配对,
// 单域查询在轮换帧内容跳一周期演化 = 场景云影 4Hz 明暗跳变 (风主#15900)。
// prev 空窗 (首周期/重置) cloudBlend=1 → prev 采样分支不执行。
#define cloudBlend r9.w
#define occSunUvP  r21.xy
#define occUpUvP   r21.zw

Texture2D sceneTex : register(t0);                 // 图片渲染原样 (g_dx11.sceneTex)
Texture2D<float4> cloudTex : register(t14);        // 云 dome show (oct uv, a=1-T 遮挡)
Texture2D<float4> cloudPrevTex : register(t15);    // (#3139十轮b) 云 dome prev (crossfade 对)
Texture2D<float4> meanRGTex : register(t13);       // 1×1 R16G16F 均值归约 (sum,cnt)
SamplerState samp : register(s0);
// (#3959) LIT_VS: 云遮挡 4 个每帧常量 texel 由 vs_full_lit(LIT_CLOUD_OCC) 在
// VS 每顶点采一次 noperspective 插值传入 (全屏 quad 4 顶点 vs 每像素 7.47M 次),
// PS 端不再采样; 值逐位相同 → cloudShadowMul 数学不变。未定义时走原每像素采样
// (VS 编译失败/源缺失的回退路径, drawQuadLit vsLit=null)。
#ifdef LIT_VS
struct PS_IN {
    float4 pos : SV_POSITION; float2 uv : TEXCOORD0;
    noperspective float4 cLit0 : TEXCOORD1;   // xy=(occlSun, occlUp) show 域
    noperspective float4 cLit1 : TEXCOORD2;   // xy=(occlSun, occlUp) prev 域
};
#else
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
#endif

// 屏幕像素 → 图片 UV (与 ps_sky 同一 ImageXform 刚性矩形; 图片边界即
// 光照域边界 — 软体 deform 与 ps_sky 门控同样作用于此判定之后)
float2 pixelToImageUV(float2 px) {
    float2 d = px - imageCenter;
    float2 l = float2(cosSin.x * d.x + cosSin.y * d.y,
                      -cosSin.y * d.x + cosSin.x * d.y);
    return float2(l.x / max(imageDisp.x, 1e-3) + 0.5,
                  l.y / max(imageDisp.y, 1e-3) + 0.5);
}

// 场景光照评分 (#9631, 自 ps_sky 原样迁出): 时间/天气导致的明暗/颜色
// 影响全图。gamma 往返保持照片反差特性, 不走 ACES。
// (#2873 风主令#14446④) 云影遮挡 — dome show 的 a = march 视程遮挡 (1-T),
// 沿太阳方向取样 = 阳光穿层被挡程度, 沿天顶方向取样 = 天空漫射被挡程度;
// 覆盖率/密度/厚度全部经 march 消光体现在 a → 三滑条拉满场景可见变暗
// (旧只有 cloudCov>0.55 stormF, den/thk 对场景光照零影响)。
float cloudShadowMul(float occlSunIn, float occlUpIn, float oSPIn, float oUPIn) {
    if (cloudShadowK <= 0.001 || cloudOn < 0.5) return 1.0;
    float sunUp = smoothstep(-0.02, 0.12, sunDir.y);   // 夜间无日影
    float occlSun = occlSunIn;
    float occlUp  = occlUpIn;
    // (#3139十轮b) prev 域 crossfade 对 (与 ps_sky 主合成同口径): 单域查询在
    // 轮换帧内容跳一周期演化 = 场景云影 4Hz 明暗跳变 (风主#15900 残余根因)
    if (cloudBlend < 0.999) {
        occlSun = lerp(oSPIn, occlSun, cloudBlend);
        occlUp  = lerp(oUPIn, occlUp, cloudBlend);
    }
    // (#2873③ 风主令) 主体遮挡是物理量 (穿层透射 e^-τ, τ 经 march 体现在 a),
    // cloudShadow 滑条只调影深比例 — 旧式整项乘滑条 0.3 → 满铺厚云场景仍剩 57%
    // 「阳光没有被挡住」。现按光照份额拆分: 直射份额 fd 由太阳仰角决定, 其余为
    // 天空漫射; 遮挡 = Σ(份额×该方向云遮挡), cov/den/thk 拉满 → a→1 → 收敛到
    // 地板 0.1 (风主令: 天空光照 10%)。
    // (#15921 风主令) 旧 kSun/kAmb 按层底仰角 tanB 在低日 (早晚/黄昏) 释放直射
    // 与漫射遮挡 = 早晚场景亮度>中午的亮度序颠倒根因 — 物理上低日太阳光线在
    // 远处掠穿云层 (光程更长), 且漫射天光同样来自层下天空 — 遮挡只看 dome 内容
    // (occlSun/occlUp 满铺≈1), 与太阳仰角无关。
    float fd = 0.65 * sunUp;                       // 直射占天光份额
    // (#2873③) 面积权重: 场景无阴影投影, 单 texel 遮挡会因太阳恰好落在一朵云上
    // 而把整幅画面压到地板 (稀疏云也全黑)。按云覆盖率折算随机点的受光概率 =
    // 面积平均遮挡 (漫射同样按 dom 天顶遮挡 × 覆盖率)。
    float occ = saturate(cloudCov) * (occlSun * fd + occlUp * (1.0 - fd));
    return max(saturate(1.0 - (0.85 + 0.15 * cloudShadowK) * occ), 0.1);
}

float3 sceneLight(float3 disp, float shK) {
    if (lightInfl <= 0.001) return disp;
    // #2795 白天快路径: sat/con 恒等 (CPU 判定 lightKGOn=1) 时 gamma 往返
    // pow(pow(x,2.2)*k,1/2.2) ≡ x·pow(k,1/2.2) (k 均匀每帧常量, CPU 预算
    // G 已含 lerp(1,k0,lightInfl)) — 每像素省 2×vec3 pow (~36 ALU);
    // 数学精确等价 (浮点舍入差 ~1e-7 不可见)。夜间走原链 (adapt 需 GPU
    // meanLum, CPU 无法预算)。
    if (lightKGOn > 0.5)
        return lerp(disp, saturate(disp * lightKG * shK), saturate(lightInfl));
    float nightF = 1.0 - dayF;
    float duskF = exp(-abs(sunDir.y) * 5.5);
    float stormF = smoothstep(0.55, 1.0, cloudCov);

    // HDR 强度: 昼 1.0 → 夜 0.14 (月光抬升)
    float inten = lerp(1.0, 0.14 + 0.06 * moonI, nightF);
    // #12675 风主令: 浑浊整体降低天空光照 — 雾霾吸光压暗 (与 CPU
    // weather::hazeAmbientMul 同常数 exp(-1.5·τM), τM=0.030·turb^1.3)
    inten *= exp(-0.045 * pow(max(turbidity, 0.0), 1.3));
    // (#2873② 风主令) turb=0 低日「过于暗淡」根修: 洁净大气低日直射仍强
    // (skSunTransmit 透射 lum≈0.22), 旧式只有 warmTint 压 G/B → 场景被压成暗棕,
    // 完全不符合现实 (真实金色时刻亮度接近日间、色温暖)。浊度↑不增亮, 保持
    // #12657/#12675「浑浊压暗」语义; CPU 快路径同式镜像 (dx11_sky lightKG)。
    float golden = 1.0 - smoothstep(0.02, 0.30, sunDir.y);
    inten *= lerp(1.0, 1.6, golden * (1.0 - saturate(turbidity / 5.0)));

    // 亮度自适应 (#2316 GPU直通零回读): cnt>8 有效时 sum/cnt clamp
    float2 mr = meanRGTex.Load(int3(0, 0, 0)).xy;
    float meanLum = (mr.y > 8.0) ? clamp(mr.x / max(mr.y, 1.0), 0.02, 1.0) : imgMeanLum;
    float adapt = clamp(0.45 / max(meanLum, 0.06), 0.55, 2.2);
    inten *= lerp(1.0, adapt, nightF * 0.85);

    // (#14948根修) 旧"风暴压暗" storm=lerp(1,0.52,stormF) 与 #2873 的 cloudShadowMul
    // 双重计入同一云量遮挡(cov>0.55  Legacy × march物理遮挡) ⇒ 满铺云照片被压到
    // ≈1/3亮度(风主"有天空的图片全图显示为半透明/切图后图片完全不显示")。遮挡量
    // 唯一权威=shK(下方按显示域直乘, cov/den/thk拉满仍收敛地板0.1, #2873语义不变);
    // stormF 只保留色彩语义(sat 去饱和), 不再参与亮度链。

    // 闪电瞬时打光 (#9632): 夜间效果最显著
    float flashTint = 0.0;
    if (flashI > 0.001) {
        inten += flashI * (2.6 + 1.6 * nightF);
        flashTint = flashI * 0.35;
    }

    // 色相: 晨昏暖橙 / 夜间月光蓝 / 闪光冷白
    // #2524 晨昏全局橙红调增强 (风主: 天空光照对图片全局影响要偏橙红):
    // 色相加深 (G/B 再压) + 强度 0.6→0.9, 与 skSunTransmit 饱和外推同族
    float3 warmTint  = lerp(float3(1, 1, 1), float3(1.14, 0.72, 0.42), duskF * 0.9);
    float3 nightTint = lerp(float3(1, 1, 1), float3(0.62, 0.74, 1.12), nightF * 0.85);
    float3 tint = warmTint * nightTint;
    tint = lerp(tint, float3(0.85, 0.92, 1.12), flashTint);

    // HDR 曝光 (线性域)。光照系数乘 exposure: 天空/海洋线性域同乘
    // (ps_sky lin*exposure / ocean skTonemap(col,exposure)), 天空投到
    // 场景的光强与之成正比 — 曝光调节时图片亮度与天空海洋同步变化
    float3 lin = pow(saturate(disp), 2.2);
    lin *= lerp(1.0, inten * tint * exposure, lightInfl);   // (#14948) storm 已删(见上), 遮挡只由 shK
    float3 g = pow(saturate(lin), 1.0 / 2.2);
    // (#2873③ 风主令) 云影遮挡按**显示域**压暗 — 快路径 (lightKGOn) gamma 往返
    // 已折叠, shK 本就直乘显示值; 旧式乘在线性域使两路相差 γ^2, 满铺厚云场景
    // 实测仍剩 36% (风主令: cov/den/thk 拉满 → 天空光照 10%)。
    g *= shK;

    // 调色 (gamma 域, 图片编辑式): 饱和度 + 对比度
    // #2524: 晨昏饱和度抬升 (橙红调更浓)
    float sat = lerp(1.0, 0.74, nightF * 0.8)
              * lerp(1.0, 1.18, duskF * 0.65)
              * lerp(1.0, 0.88, stormF * 0.7);
    float con = lerp(1.0, 0.94, nightF * 0.7)
              * lerp(1.0, 1.06, duskF * 0.4);
    if (abs(sat - 1.0) > 0.003) {
        float lum = dot(g, float3(0.299, 0.587, 0.114));
        g = lerp(float3(lum, lum, lum), g, sat);
    }
    if (abs(con - 1.0) > 0.003)
        g = lerp(float3(0.5, 0.5, 0.5), g, con);

    return lerp(disp, saturate(g), saturate(lightInfl));
}

float4 main(PS_IN i) : SV_Target {
    // 光照域 = 图片内部; 域外不写 (旧 return s 为快照恒等写回, 改 discard 省采样+写)
    float2 iuv = pixelToImageUV(i.pos.xy);
    if (any(iuv < 0.0) || any(iuv > 1.0)) discard;
    float4 s = sceneTex.Sample(samp, i.uv);
    // 云影遮挡: LIT_VS=VS 插值常量 (零采样) / 否则每像素采 4 固定 texel
#ifdef LIT_VS
    float shK = cloudShadowMul(i.cLit0.x, i.cLit0.y, i.cLit1.x, i.cLit1.y);
#else
    // 门控与 cloudShadowMul 内部同式: 云影关/无云时不采 texel; prev 域仅
    // crossfade 期(<0.999)采样 — 与原 cloudShadowMul() 内联采样节奏逐项一致
    float shK = 1.0;
    if (cloudShadowK > 0.001 && cloudOn >= 0.5) {
        float oS = cloudTex.SampleLevel(samp, occSunUv, 0).a;
        float oU = cloudTex.SampleLevel(samp, occUpUv, 0).a;
        float oSP = 0.0, oUP = 0.0;
        if (cloudBlend < 0.999) {
            oSP = cloudPrevTex.SampleLevel(samp, occSunUvP, 0).a;
            oUP = cloudPrevTex.SampleLevel(samp, occUpUvP, 0).a;
        }
        shK = cloudShadowMul(oS, oU, oSP, oUP);
    }
#endif
    // (#2564) HDR wrap: sceneLight 公式域=显示空间(gamma往返保持照片反差)
    // 线性快照先解码到显示域, 处理后编码回线性存储; LDR 分支逐字节同旧
    float3 rgb = s.rgb;
    const bool wrapped = (hdrOut > 0.5);
    if (wrapped) rgb = pow(max(rgb, 0.0), 1.0 / 2.2);
    float3 lit = sceneLight(rgb, shK);
    if (wrapped) lit = pow(saturate(lit), 2.2);
    return float4(lit, s.a);
}
