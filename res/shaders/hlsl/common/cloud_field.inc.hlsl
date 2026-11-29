
// ============================================================================
// cloud_field.inc.hlsl — 体积云密度场 / 云影查询 (单一实现)
//
// 消费者: sky/ps_clouds.hlsl (屏上缓冲当帧 march: 散射+遮挡)、
// sky/ps_cloud_columns.hlsl (每帧重烘云柱图: 顶高 + 向光光学深度)、
// sky/ps_cloud_occ.hlsl (八面体遮挡小图: 只累光学深度, 供海洋云影/光柱按方向查)。
// 调用方各自从 CB 填 CFParams 并把采样资源作参数传入 — 不存在第二份噪声代码。
//
// (#2865 Phase5⑥) **平流/门限漂移偏移由 CPU 逐帧积分** 并以"偏移米"传入 CB
// (旧 shader 端 wind·timeSec 用当日时刻秒 ⇒ wind·3e4 = 常量偏移 + float32 ulp
//  ≈0.5m 量化 = 拖 timeOfDay 整片跳变 + 漂移步进)。各域偏移按自身资产周期取模。
//
// 噪声/形态口径 = 参考 godot-volumetric-cloud-demo-v2 clouds.glsl density()
// (L109-137): 大尺度域一次 fetch + detail(小尺度)域一次 fetch, **无每步 fbm 链**;
// 天气场逐采样点一次 texture fetch (参考 weather_at 同源 — 沿射线连续变化 =
// 云团有疏密过渡与厚度变化; 每射线只算一次会退化成"无规则大片面团")。
// ============================================================================
#ifndef FCC_CLOUD_FIELD_INC_HLSL
#define FCC_CLOUD_FIELD_INC_HLSL
#include "hlsl/common/sky_common.hlsl"

// ── 域周期 (单一来源; CPU 取模与 shader 采样标度必须同值) ──
// base 噪声资产域 = p/12500 (CPU bake 周期化平铺) ⇒ 纹素 12500/128 = 97.66m
static const float kShapeDomainM = 12500.0;
static const float kNoiseTexelM = kShapeDomainM / 128.0;
// detail 资产域 = p/1000 (32³, 独立 worley) ⇒ 纹素 31.25m
static const float kDetDomainM = 1000.0;
static const float kDetTexelM = kDetDomainM / 32.0;
// (#2865 Phase2-GT⑥) 天气图域标度 = 参考 weather_scale 0.00006 ⇒ 1/0.00006 ≈ 16.7km
// (烘焙域与消费端 uv 折算必须同值 — ps_cloud_weather 周期瓦片即此世界范围)
static const float kWeatherDomainM = 1.0 / 0.00006;
// (#2865 Phase9①父令) 每米消光系数 = **参考 cloud_sky.gd `density = 0.05` 逐式照抄**
// (视链 / 柱图 / 遮挡图同一常数); 我们的密度滑条只作倍率 ⇒ extK = saturate(cfDens)*0.05。
// 参考壳厚 2500m ⇒ 竖向满密度光学深度 125; 我们 thick 滑条更大 ⇒ od 更大 ⇒ beers 只在
// 薄缘起作用 = **参考本性** (云体主要靠 ambient), 不得为此另加标度常量 (#2865 Phase9③父令)。
static const float kExtCoefPerM = 0.05;
// (#2865 Phase9②父令) cfGateMod (覆盖率门限噪声) 是 dome-era 自创 — **删除**: 参考
// weather_coverage = cloud_coverage * weather.b 无任何门制噪声; 演化改由参考时基漂移
// (detail 域 detailed_pos*40 / time*40) 驱动。旧 kGateScale=0.00035 随之退役。

// ── 云场参数包 (调用方 CB 填充, 全部当帧实时值) ──
// ⚠️ 字段名一律 cf* 前缀: 消费端把 CB 槽写成 `#define coverage r3.x` 之类的宏,
// 预处理器连成员访问里的同名标识符也展开 (f.coverage → f.r3.x = X3018, 实测踩坑)。
struct CFParams {
    float cfBase;      // 云底高度 m
    float cfThick;     // 云层厚度 m
    float cfCov;       // 覆盖率滑条 0..1
    float cfDens;      // 密度滑条 (消光标度)
    float cfDetail;    // 细节侵蚀增益滑条 (参考固定 0.4, 本值 ≤1 时同参考)
    float2 cfDriftWx;  // **天气图域**平流偏移 (米) — CPU 积分 min(|w|·0.25,60), mod kWeatherDomainM
    float2 cfDriftXZ;  // **形状(噪声)域**平流偏移 (米) — CPU 积分原始 m/s, mod kShapeDomainM
                       //   (参考 L114 `p.xz += 20*cloud_pos*0.6` = 12·wind_speed m/s;
                       //    本实现按父令取 raw m/s 1:1, 见对照清单)
    float2 cfDriftDetXZ;// detail 域水平偏移 (米) — 参考 L128 `p.xz -= detailed_pos*40`
                       //   ⇒ windDir·40 m/s 常量 (不乘风速、不乘 evolve)
    float cfDriftDetY; // detail 域竖向翻腾 (米) — 参考 L129 `p.y -= time*40` (墙钟常量);
                       //   本实现映射为 40·evolve m/s (**有意偏离**, 满足风主"演化滑条必须
                       //   有用"; evolve=0 ⇒ 整场严格静止)
    float cfBrush;     // 云交互场有效 (R=生成 / G=驱散)
    float4 cfTrailAabb;// 交互场世界 xz AABB (xmin,xmax,zmin,zmax) — 域外整段剔除
    // (#2865父令07:08②) **性能档分位隔离**: mip 预滤波必须独立成档 (与柱图/视步降捆绑时
    // 无法归因 — 实测预滤波使 covRatio -38%)。只对**视线链** (mip=0) 生效, 光链样本仍按
    // 参考 mip=j ⇒ 覆盖/遮光度数学只受视链采样档影响。
    float cfLodBiasBase;   // large 域视链 mip 偏移 (0 = 参考 max(mip-2,0))
    float cfLodBiasDet;    // detail 域视链 mip 偏移 (0 = 参考 max(mip,0))
};


// ── 参考 clouds.glsl L60-63 hash (iq shadertoy 4sfGzS) — **已退役** (#2864 10:35 闪烁令①):
//    旧 march jitter 用它 hash(pEnter·10), 相机移动时输入连续变化 ⇒ 输出高频重排 (无 TAA
//    ⇒ 边缘闪烁), 大数量级 frac 量化仅 16~500 级 (脏颗粒); 现 jitter = ps_clouds 端像素
//    坐标 IGN。函数保留备 A/B 取证 (不再被调用) ──
float cfHashIq3(float3 p) {
    p = frac(p * 0.3183099 + 0.1);
    p *= 17.0;
    return frac(p.x * p.y * p.z * (p.x + p.y + p.z));
}

// ── 天气图查询 (#2865 Phase1b): **逐采样点一次 fetch** (参考 weather_at 同源) ──
// 烘焙纹理 (ps_cloud_weather, 512² RGBA16F): R=云型 cloudType, B=覆盖 wb — 与参考
// weather_noise (.r/.b) 同通道语义; 域 = kWeatherDomainM ≈16.7km 周期瓦片。
// **风平流偏移由 CPU 积分后直接加在采样 uv 上** (#2865 Phase5⑥) ⇒ 零重烘、当帧实时。
// grad 四门限由 cloudType 查静态表 — 与烘焙前公式逐项同系数 (ps_cloud_weather)。
void cfWeatherFetch(Texture2D wxTex, SamplerState smpW, CFParams f, float2 xz,
                    out float4 grad, out float wb) {
    // 参考 L176 `texture(weather_noise, p.xz*0.00006 + 0.5 + weather_pos)` — **+0.5 居中**
    // (A/B 加载参考 weather.bmp 时逐像素对齐的必要条件; 本瓦片周期性下不影响视觉)
    float2 wq = (xz - f.cfDriftWx) / kWeatherDomainM + 0.5;
    float4 v = wxTex.SampleLevel(smpW, frac(wq), 0);
    float ct = v.r;                       // 云型 (cumulus 占主, stratus 少数)
    wb = v.b;                             // 覆盖 — 参考 weather_coverage = cov*weather.b,
                                          // **无上限、无门制噪声** (#2865 Phase9②父令删 gate)
    float wS = 1.0 - saturate(ct * 2.0);
    float wSC = saturate(1.0 - abs(ct - 0.5) * 2.0);
    float wC = saturate(ct - 0.5) * 2.0;
    grad = float4(0.02, 0.05, 0.09, 0.11) * wS
         + float4(0.02, 0.20, 0.48, 0.625) * wSC
         + float4(0.01, 0.0625, 0.78, 1.0) * wC;
}

// ── 云密度场 (#2865 Phase9: **逐式照抄参考 clouds.glsl density() L109-137**) ──
// 第三参 `mip` = 参考同名入参 (父令①: 一次传入、两域各自偏移) —
//   large 域 = max(mip-2, 0) (参考 L117 `textureLod(large, p*0.00008, mip-2.0)`)
//   small 域 = max(mip, 0)    (参考 L132 `textureLod(small, p*0.001, mip)`)
// 视链 mip=0 ⇒ 两域钳 0 (满细节); 光链 j=0..5 ⇒ large={0,0,0,1,2,3}/small={0..5};
// 远采 mip=5 ⇒ large=3/small=5。旧 `stepM·0.35` 预滤波是 dome-era 自创 (固定脏颗粒
// 根因之一), 整段删除。base 资产 = largeT (128³ PW, p/kShapeDomainM ≡ p*0.00008 ✓);
// detail 资产 = smallT (独立 worley 32³, p/kDetDomainM ≡ p*0.001 ✓)。band = 笔迹占据度。
float cfDensity(CFParams f, float3 p, float mip, out float band,
                Texture3D largeT, Texture3D smallT, SamplerState smpN,
                Texture2D trailT, SamplerState smpTrail,
                Texture2D wxTex, SamplerState smpW) {
    float4 grad; float wb;
    cfWeatherFetch(wxTex, smpW, f, p.xz, grad, wb);   // 参考 L176: 逐采样点一次 fetch

    // 视链档偏移只对 mip=0 (视线链) 生效 — 光链样本 (mip=j/5) 保持参考级 (分位隔离)
    const float viewK = (mip <= 0.0) ? 1.0 : 0.0;
    const float lodBase = max(mip - 2.0, 0.0) + viewK * f.cfLodBiasBase;
    const float lodDet = max(mip, 0.0) + viewK * f.cfLodBiasDet;

    // 参考 GetHeightFractionForPoint(L77-80) — 球壳 (|p|-b)/(t-b) 在我们平面模型里
    // 等价于 (p.y-base)/thick (父令确认 ✓)
    float hf = saturate((p.y - f.cfBase) / max(f.cfThick, 1.0));

    // 形状域平流 = 参考 L114 `p.xz += 20.0*cloud_pos*0.6` (在 large fetch **之前**, 只作用于
    // base 噪声)。本实现按父令⑥取 raw m/s 1:1 (参考 = 12·wind_speed m/s — 差异记入对照清单);
    // 采样域取 -offset ⇒ 云沿 +wind 漂移。演化角归一平移 (自创) 已删。
    float3 pb = p - float3(f.cfDriftXZ.x, 0.0, f.cfDriftXZ.y);

    // ── #2851/#2863 云交互 = 方向域单采样双通道 (规则见 sky_common skTrailRefH) ──
    //   R(生成): 按族别竖向窗 skTrailRod 自云底起立成立柱; G(驱散): trHole 只削天然云。
    //   (#13762) 域剔除: AABB 外场恒 0 → 整段跳过, 与域内路径数学等价; 边缘 3% 带
    //   smoothstep 羽化 (残余域估计误差不再切出矩形台阶 = march 块状硬边根因)。
    // (#2865 Phase6③父令) **提前到 base 噪声 fetch 之前** — 配合下面的稀疏覆盖早退。
    float bandMask = 0.0;
    float trHole = 0.0;
    if (f.cfBrush > 0.5 && p.y > 1.0) {
        float2 cRay = skTrailRayC(p);
        float2 domLo = float2(f.cfTrailAabb.x, f.cfTrailAabb.z);
        float2 domHi = float2(f.cfTrailAabb.y, f.cfTrailAabb.w);
        float2 tD = (cRay - domLo) / (domHi - domLo + 1e-9);
        float2 eD = smoothstep(0.0, 0.03, tD) * (1.0 - smoothstep(0.97, 1.0, tD));
        float domW = eD.x * eD.y;
        if (domW > 0.001) {
            float2 tuv = (cRay + 40960.0) * (1.0 / 81920.0);
            float2 ef = smoothstep(0.0, 0.03, tuv)
                      * (1.0 - smoothstep(0.97, 1.0, tuv));
            float4 tr = trailT.SampleLevel(smpTrail, tuv, 0) * (ef.x * ef.y);
            bandMask = skTrailBrush(tr.r)
                     * skTrailRod(hf, skTrailDev(f.cfBase, f.cfThick), f.cfThick) * domW;
            if (bandMask > 0.0) {
                // (#2865父令09:53③ / 风主#14377"生成不应驱散") 带体 = **笔迹本体 × brush ×
                // 高度窗 × 渐隐** — 不再乘噪声调制 (旧 bmN 3D fetch), 也不被驱散场(G)削自身
                // 边缘 (旧 `1 - tr.g·saturate(b-a)`); G(trHole) 只作用于天然云 wcNat。
                // ⇒ 带体是"该区域额外 density", 光影由同一条 march 光链算出 (#14421)。
            }
            trHole = tr.g * domW;
        }
    }
    band = bandMask;

    // ── coverage (参考 L123-125: wc = cov·wx.coverage, 无自创上限 #2865 Phase2-GT③) ──
    // 天然链与笔迹链分开算再取并集 (#2864父令P2-B): #2730 的 1/3 只属于笔迹材质,
    // trHole(G) 仍只削天然云。窗口宽度 = 参考 wc (winW 下限/shape 归一已废)。
    float wcNat = saturate(f.cfCov) * wb * (1.0 - trHole);
    // (#2865 Phase6③父令 → Phase9 标注为**等价早退性能档**) 天然覆盖可忽略 (≤0.02) 且无
    // 笔迹材质 ⇒ 返回 0。等价数学性 (与消光常数无关的界): 该点密度 d ≤ wcNat·baseU ≤ 0.02,
    // 沿整条穿层路径累计 τ ≤ 0.02×kExt(0.05)×穿层厚度(≤8km) = 0.008 ⇒ T 变化 <0.8%,
    // beers/powder 项更小到不可辨; 而省掉 base 3D fetch + fbm + detail fetch (march 主成本,
    // colFilled≈0.12 ⇒ 绝大多数采样点走此路)。
    if (wcNat <= 0.02 && bandMask <= 0.0) return 0.0;

    // 参考 L117-122: textureLod(large, p*0.00008, mip-2) → fbm → remap (级 = lodBase =
    // max(mip-2,0), 与参考同偏移)
    float4 n = largeT.SampleLevel(smpN, pb / kShapeDomainM, lodBase);
    float fbm = n.g * 0.625 + n.b * 0.25 + n.a * 0.125;
    float base = skRemap(n.r, -(1.0 - fbm), 1.0, 0.0, 1.0);

    // 高度剖面四门限 (参考 densityHeightGradient(hf, weather.r): 底缘渐入→主体→顶缘渐出)
    float g = smoothstep(grad.x, grad.y, hf) - smoothstep(grad.z, grad.w, hf);
    if (g <= 0.0 && bandMask <= 0.0) return 0.0;   // 晴空零成本早退

    float wcBand = max(wcNat, bandMask);
    float gEff = max(g, bandMask);
    float baseU = skRemap(base * gEff, 1.0 - wcBand, 1.0, 0.0, 1.0);
    float densNat = baseU * wcNat;                  // 参考 base_cloud *= weather_coverage
    float densBand = baseU * wcBand * (1.0 / 3.0);  // #2730 笔迹材质 ×1/3
    base = max(densNat, densBand);                  // 并集

    // ── detail 侵蚀 (参考 L127-136: 独立资产 smallT, 域 p*0.001 = kDetDomainM) ──
    // detail 平流在 large fetch **之后**叠加 (参考 L128-129 `p.xz -= detailed_pos*40;
    // p.y -= time*40` ⇒ 同一 p 累积两个域偏移, 顺序敏感): 水平 = windDir·40 m/s 常量
    // (不乘风速、不乘 evolve), 竖向 = 40·evolve m/s (参考是墙钟常量 `params.time`,
    // 此处映射到演化滑条 = **有意偏离**, 满足风主"演化参数必须有用"; evolve=0 ⇒ 静止)。
    float3 pd = pb - float3(f.cfDriftDetXZ.x, f.cfDriftDetY, f.cfDriftDetXZ.y);
    float3 hn = smallT.SampleLevel(smpN, pd / kDetDomainM, lodDet).rgb;   // 级 = mip (参考 L132)
    float hfbm = hn.r * 0.625 + hn.g * 0.25 + hn.b * 0.125;
    hfbm = lerp(hfbm, 1.0 - hfbm, saturate(hf * 4.0));         // 参考: hfbm 按高度反相
    // 侵蚀强度 = 参考固定 0.4; 旧 lerp(0.75,1.75,cfDetail)·detFade 自创增益 (detail
    // 滑条=2 ⇒ 1.75× = 参考 4.4×) 把高频 detail 切成丝条/霉斑 + 微动整片翻转 =
    // 严重闪烁根因 (#2865 Phase2-GT①)。滑条只在合理区间缩放这一项, 不许 >1。
    base = skRemap(base, hfbm * (0.4 * saturate(f.cfDetail)) * hf, 1.0, 0.0, 1.0);

    // 高度 pow (参考 L136: pow(base,(1-hf)·0.8+0.5) — 底致密顶絮)
    return pow(saturate(base), (1.0 - hf) * 0.8 + 0.5);
}


// ── (#2865父令09:41 P0) 全分辨率 **detail 再注入** 采样 (合成端逐屏幕像素一次) ──
// 低尺 march + tent 上采把 145m 级 detail 抹平 ⇒ "乳浊团无咬边"。此处按与 march **同域
// 标度、同平流偏移**的世界坐标采 detail(32³ mip0) + base 高频通道(A)，得高频侵蚀度
// h∈[0,1]，供合成端做零均值增益微调 (m=1+gain·(2h-1), 均值 1 ⇒ 覆盖统计不漂移)。
// 只 2 tap; 不做时域混合、不做透明叠加 (介质合成 C = base·T + L 不变)。
float cfHfDetail(CFParams f, float3 p, Texture3D largeT, Texture3D smallT,
                 SamplerState smpN) {
    float3 pb = p - float3(f.cfDriftXZ.x, 0.0, f.cfDriftXZ.y);
    float hf = saturate((p.y - f.cfBase) / max(f.cfThick, 1.0));
    float3 pd = pb - float3(f.cfDriftDetXZ.x, f.cfDriftDetY, f.cfDriftDetXZ.y);
    float3 hn = smallT.SampleLevel(smpN, pd / kDetDomainM, max(f.cfLodBiasDet, 0.0)).rgb;
    float hfbm = hn.r * 0.625 + hn.g * 0.25 + hn.b * 0.125;
    hfbm = lerp(hfbm, 1.0 - hfbm, saturate(hf * 4.0));      // 参考: 按高度反相
    float fine = largeT.SampleLevel(smpN, pb / kShapeDomainM,
                                    max(1.0 + f.cfLodBiasBase, 0.0)).a;
    return saturate(hfbm * 0.7 + fine * 0.3);
}

// ── 云影 = 查当帧**八面体遮挡图**的光学量 (不是 radiance) ──
// 缓冲约定 (ps_cloud_occ): a = 沿视线遮挡度 (=1-T) — 与屏上云图/光柱同一帧同源。
// 坐标闭合: occ march 以 rd = skOctDecode(uv) 建射线, 消费端以 uv = skOctEncode(rd)
// 回查 ⇒ sky_common skOctEncode/skOctDecode 互逆 ⇒ 影子与云体零错位。
// P = 水面点, L = 光源方向; S = P 沿 L 与云层板中的交点 (世界位置),
// d = normalize(S - camPos) = "经过 S 的那条视线" ⇒ 命中可见云的同一根云柱。
// 路径几何: od_d 沿 d 穿层 ∝ 1/d.y, 光源斜程 ∝ 1/L.y ⇒ od_sun = od_d·d.y/L_y。
// oct 图覆盖整个上半球 ⇒ 相机背后的云同样可查 (转背不失影子); 唯一无影条件
// = L.y <= 0.02 (光源在地平线下, 本就没有直射投影)。
float cfCloudShadow(Texture2D cloudOcc, SamplerState smp, CFParams f,
                    float3 camPos, float3 P, float3 L) {

    if (L.y <= 0.02) return 1.0;
    float Ly = max(L.y, 0.15);
    // 云层板中面 hMid = base + 0.35·thick (与 march 同一质量集中面约定)
    float hMid = f.cfBase + 0.35 * f.cfThick;
    float3 S = P + L * ((hMid - P.y) / Ly);
    float3 d = normalize(S - camPos);
    if (d.y <= 0.01) return 1.0;
    float a = cloudOcc.Sample(smp, skOctEncode(d)).a;
    float odSun = -log(max(1.0 - saturate(a), 1e-4)) * d.y / Ly;
    return lerp(1.0, exp(-odSun), saturate(Ly * 2.5));
}

#endif // FCC_CLOUD_FIELD_INC_HLSL
