
// ============================================================================
// sky_common.hlsl — 天空/海洋共享库: 程序化噪声 + 解析大气散射 + 虚拟相机
//
// 被 hlsl/sky/ps_clouds.hlsl, hlsl/sky/ps_sky.hlsl, hlsl/ocean/ps_ocean.hlsl
// 经 #include 文本展开共用 (shaderMgr 加载期展开)。
// 仅函数/常量, 不声明 cbuffer — 各 PS 自持 cbuffer 并以实参传入。
//
// 坐标系 (世界空间): +Y 上, +Z 视线中心前方, +X 右。
// 图像 UV: (0,0)=左上, +v 向下 (与线框/mask 同空间)。
// 相机模型: 全图高 = fovV, 全图宽 = fovH (由 aspect 派生),
//   地平线 (仰角0) 位于图像 v = horizonV。
// ============================================================================
#ifndef FCC_SKY_COMMON_HLSL
#define FCC_SKY_COMMON_HLSL

static const float SKY_PI = 3.14159265358979;

// ----------------------------------------------------------------------------
// 噪声库 — 全程序化 (无纹理资源)
// ----------------------------------------------------------------------------
float skHash11(float p) {
    p = frac(p * 0.1031);
    p *= p + 33.33;
    p *= p + p;
    return frac(p);
}
float skHash12(float2 p) {
    float3 p3 = frac(float3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}
float skHash13(float3 p3) {
    p3 = frac(p3 * 0.1031);
    p3 += dot(p3, p3.zyx + 31.32);
    return frac((p3.x + p3.y) * p3.z);
}
float3 skHash33(float3 p3) {
    p3 = frac(p3 * float3(0.1031, 0.1030, 0.0973));
    p3 += dot(p3, p3.yxz + 33.33);
    return frac((p3.xxy + p3.yxx) * p3.zyx);
}

// value noise 2D — 平滑插值
float skNoise2(float2 p) {
    float2 i = floor(p), f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = skHash12(i);
    float b = skHash12(i + float2(1, 0));
    float c = skHash12(i + float2(0, 1));
    float d = skHash12(i + float2(1, 1));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}
// gradient noise 3D (Perlin) — #2100 颗粒根治: value noise 的格点值
// 经三线性插值在云面放大后呈"块粒"质感 (风主"颗粒感严重"); 梯度噪声
// 内插的是方向点积 (C² 连续) = 参考项目预烘 Perlin-Worley 的 ALU 等价
float skNoise3(float3 p) {
    float3 i = floor(p), f = frac(p);
    float3 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);   // quintic C²
    float n = 0.0;
    [unroll] for (int c = 0; c < 8; c++) {
        float3 o = float3(c & 1, (c >> 1) & 1, (c >> 2) & 1);
        float3 g = normalize(skHash13(i + o) * 2.0 - 1.0) * 2.0 - 1.0;
        n += dot(g, f - o)
           * ((c & 1) ? u.x : 1.0 - u.x)
           * (((c >> 1) & 1) ? u.y : 1.0 - u.y)
           * (((c >> 2) & 1) ? u.z : 1.0 - u.z);
    }
    return saturate(n * 0.7071 + 0.5);   // 归一化到 0..1 (保持 fbm 幅度域)
}

// FBM 2D — octaves 固定上限, amp 控制实际用量 (编译期展开)
float skFbm2(float2 p, int octaves, float lac, float gain) {
    float v = 0.0, a = 0.5;
    [unroll] for (int i = 0; i < 6; i++) {
        if (i >= octaves) break;
        v += a * skNoise2(p);
        p = p * lac + float2(11.7, 27.3);
        a *= gain;
    }
    return v;
}
// FBM 3D — 体积云主体
float skFbm3(float3 p, int octaves, float lac, float gain) {
    float v = 0.0, a = 0.5;
    [unroll] for (int i = 0; i < 6; i++) {
        if (i >= octaves) break;
        v += a * skNoise3(p);
        p = p * lac + float3(13.1, 7.7, 27.3);
        a *= gain;
    }
    return v;
}
// 真 Perlin 梯度噪声 (#2100 云专用): 旧 skNoise3 的 normalize(标量)=sign()
// 退化为 (1,1,1)/(-3,-3,-3) 对角平面波, fbm 对比度过高 (n std 0.225 vs 真
// Perlin 0.09) = 云面海绵状微斑驳源。ps_ocean/ps_sky 已认可观感不动, 仅
// ps_clouds 换用本版 (C² 连续单位梯度, 值域 saturate(n·0.7071+0.5) 同族)
float skNoise3P(float3 p) {
    float3 i = floor(p), f = frac(p);
    float3 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    float n = 0.0;
    [unroll] for (int c = 0; c < 8; c++) {
        float3 o = float3(c & 1, (c >> 1) & 1, (c >> 2) & 1);
        float3 g = normalize(skHash33(i + o) * 2.0 - 1.0);
        n += dot(g, f - o)
           * ((c & 1) ? u.x : 1.0 - u.x)
           * (((c >> 1) & 1) ? u.y : 1.0 - u.y)
           * (((c >> 2) & 1) ? u.z : 1.0 - u.z);
    }
    return saturate(n * 0.7071 + 0.5);
}
float skFbm3P(float3 p, int octaves, float lac, float gain) {
    float v = 0.0, a = 0.5;
    [unroll] for (int i = 0; i < 6; i++) {
        if (i >= octaves) break;
        v += a * skNoise3P(p);
        p = p * lac + float3(13.1, 7.7, 27.3);
        a *= gain;
    }
    return v;
}
// remap — 云覆盖率塑形核心 (Guerrilla 风格)
float skRemap(float v, float lo, float hi, float nlo, float nhi) {
    return nlo + (nhi - nlo) * saturate((v - lo) / max(hi - lo, 1e-5));
}

// ----------------------------------------------------------------------------
// #2851 云交互场索引基准 (ps_clouds march / ps_sky override / ocean 云影共用)
// 场 = **方向图**: stamp 位置 = 鼠标视线与参考面 y=skTrailRefH() 的交点 XZ
// (c = refH·cotθ·dir, 只由视线方向决定)。消费侧统一按
//   skTrailRayC(p) = refH·(p.xz/p.y)
// 采样同一 texel 的两个通道 (风主#14283 两条语义同时成立):
//   · R = 生成笔迹 → 本视线的云体积段按族别竖向窗 skTrailRod 自**云底**起立成
//     立柱 (棍状): 屏幕足迹自鼠标点 (=射线与云底面交点) 向上延伸, 横向宽 = 该
//     视线距离处的笔刷世界直径投影 (透视自然、随云高远小近大);
//   · G = 驱散笔迹 → 「相机 ↔ 鼠标点云底部3D位置」整条直线上的云一律清零。
// 方向域坐标沿整条视线**恒定** → 与 march 步进无关。旧按 skTrailGenC =
// refH·p.xz/云底 采样竖直柱截面: 掠射长视路的 march 步长可达公里级, 一步跨过
// 柱交点段 → 近地平线生成体整片消失 (#2851 实测)。
// refH 取**常量** 2000m: 只是方向→场坐标的参数化标度 (stamp 与 march 必须同值),
// 常量才能与 dome 快照冻结参数解耦 (旧按 alt/thk 推导 → 滑条编辑后 live 直写用旧
// 快照 refH ≠ CPU stamp refH = 带体整片不显示 #2851)。
float skTrailRefH() {
    return 2000.0;
}
// 地平线压缩系数 κ: 映射 c = refH·dir.xz/(dir.y + κ) 使**地平线**也落到有限
// 半径 refH/κ (13.3km) → 近地平线笔迹不再落出场域 (纯平面交点 refH·cotθ 在
// θ<2.8° 时超出 ±40.96km → stamp 被拒 = 近地平线划不出云 #2851)。CPU trailRefK
// 必须同值。
float skTrailRefK() {
    return 0.15;
}
// 方向域坐标 (沿整条视线恒定: p.xz/(p.y + κ|p|) 对 p 缩放不变)
float2 skTrailRayC(float3 p) {
    return skTrailRefH() * (p.xz / (p.y + skTrailRefK() * length(p)));
}

// 轨迹场三次 B 样条：将 [-1,0]、[1,2] 各合并为一次线性插值。
float2 skTrailBs(Texture2D tex, SamplerState smp, float2 uv) {
    const float res = 2048.0;
    float2 p = uv * res - 0.5;
    float2 f = frac(p);
    float2 a = 1.0 - f;
    float2 w0 = a * a * a / 6.0;
    float2 w3 = f * f * f / 6.0;
    float2 w2 = (4.0 - 6.0 * a * a + 3.0 * a * a * a) / 6.0;
    float2 high = w2 + w3;
    float2 center = floor(p) + 0.5;
    float2 lo = (center - w0 / (1.0 - high)) / res;
    float2 hi = (center + 1.0 + w3 / high) / res;
    float2 row0 = lerp(tex.SampleLevel(smp, lo, 0).rg,
                       tex.SampleLevel(smp, float2(hi.x, lo.y), 0).rg, high.x);
    float2 row1 = lerp(tex.SampleLevel(smp, float2(lo.x, hi.y), 0).rg,
                       tex.SampleLevel(smp, hi, 0).rg, high.x);
    return lerp(row0, row1, high.y);
}

// 族别竖向发育顶 — 与 weatherAt 的 dev **同式** (厚度发育 × 云底高度族别衰减):
// 低族对流高塔(顶→层顶)/中族成层团块/高族卷状薄 sheet (风主#2845)
float skTrailDev(float base, float thick) {
    return saturate((thick - 400.0) / 2600.0)
         * (1.0 - 0.75 * smoothstep(2200.0, 4000.0, base));
}
// 笔刷占据度 (场 R 通道径向剖面 → 圆盘核心饱和/外缘絮散)
float skTrailBrush(float trR) {
    return smoothstep(0.06, 0.45, trR);
}
// 棍状竖向窗占据度 (hf = 层内归一高度, dev = 族别发育量, thick = 云层厚度)。
// 底缘紧贴云底 (=鼠标点) 起立, 顶缘 famTop 取族别发育量, 并保证**棍至少 ~300m
// 高** (薄层取满层): 否则薄云层的生成体光学厚度趋零 = 划了看不到 (风主#14283)。
float skTrailRod(float hf, float dev, float thick) {
    float famTop = max(lerp(0.16, 1.0, dev), min(1.0, 300.0 / max(thick, 1.0)));
    return smoothstep(0.005, 0.05, hf) * (1.0 - smoothstep(famTop * 0.55, famTop, hf));
}

// ----------------------------------------------------------------------------
// (#2870 风主令#14435: 生成云恢复 78aed96 链) #2731 云交互笔迹体积管剖面
// (ps_clouds march 生成段消费, 78aed96 原式)。竖向窗 = 云层体积段
// [cloudBase, cloudBase+cloudThick] (轴=段中点, 钳到整管留层内; 首交
// t0=cloudBase/dirY 超出 farEdge → >1 = 该方向无云体积可生成)。
// 返回竖向归一距离 rhoV (0=管轴, 1=管壁): 与水平归一距离 rhoH (场核径向
// 衰减) 合成 L2 圆截面; 半径 = 沉积记录 rWorld (半径场)。
// ----------------------------------------------------------------------------
float skTrailTubeRho(float3 p, float cloudBase, float cloudThick, float farEdge,
                     float rWorld) {
    float dirY = p.y / max(length(p), 1e-3);
    if (dirY <= 1e-4) return 2.0;
    float t0 = cloudBase / dirY;
    if (t0 > farEdge) return 2.0;
    float rW = max(rWorld, 8.0);
    float axis = 0.5 * (t0 + min((cloudBase + cloudThick) / dirY, farEdge)) * dirY;
    // 带体不得与云厚强相关: 轴钳到「整管留在层内」区间 — 掠射时相交段中点
    // 贴近层底会把管下半裁掉; 层厚 < 2rW 时退化贴层中面 (压扁是语义必然)
    float lo = cloudBase + rW, hi = cloudBase + cloudThick - rW;
    axis = (hi > lo) ? clamp(axis, lo, hi) : (cloudBase + cloudThick * 0.5);
    return abs(p.y - axis) / rW;
}


// ----------------------------------------------------------------------------
// 大气 — 解析单散射 (瑞利分子 + 气溶胶米氏), 通道化光学厚度 λ⁻⁴
// 线性空间; 输入输出均为线性 RGB
// ----------------------------------------------------------------------------

// 气团 (Kasten-Young): 天顶=1, 地平线≈38
// am = 1/(cos z + 0.50572(96.07995-z°)^-1.6364)
float skAirMass(float cosZenith) {
    float zDeg = degrees(acos(clamp(cosZenith, -1.0, 1.0)));
    float denom = cosZenith + 0.50572 * pow(max(96.07995 - zDeg, 1.5), -1.6364);
    return 1.0 / max(denom, 0.02);
}

// 瑞利光学厚度/气团 (650/550/460nm 实测, β∝λ⁻⁴ → R<G<B)
static const float3 skTauRayleigh = float3(0.034, 0.104, 0.222);
// 气溶胶光学厚度 (#12657 风主令: 浑浊度↑ → 天空变灰变暗, 绝不增亮):
// 幂律映射 — 0=纯瑞利湛蓝 / 2≈洁净(OD0.07) / 6≈霾(0.49) / 10≈浓浊(1.2)
static const float skTauAerosolK   = 0.030;
static const float skTauAerosolPow = 1.3;
float skTauAerosol(float turbidity) {
    return skTauAerosolK * pow(max(turbidity, 0.0), skTauAerosolPow);
}
// 气溶胶下限 (#2873 风主令#14446③): 真实大气不存在零气溶胶 — turb=0 时纯瑞利
// 在低日 (AM≈20+) 把 G/B 消到 ≈0 → 天空/云/场景全面过暗 (实测天顶显示值 ≈74,28,17),
// 「完全不符合现实」。下限 τM=0.045 (≈浊度1.6) 提供较平坦消光 + 米氏前向峰 aureole;
// 正午 AM1.5 仅增 0.067 OD (<3%) → turb0 晴空湛蓝基线不回归。
static const float skAerosolFloor = 0.045;
float skTauAerosolEff(float turbidity) { return skTauAerosol(turbidity) + skAerosolFloor; }
// 瑞利多次散射填充 (有界, 与气溶胶 fill 同语义): 单散射场在厚气团 (低日/地平线)
// 下漫射亮度塌到 ≈0, 真实大气经多次散射仍保持亮蓝灰幕。
static const float skRayleighMulti = 1.6;
// 单次散射反照率 ω: 脏霾吸光多(ω低=压暗) → 浊雾端略升(灰白雾幕感)
static const float skOmegaMin = 0.45;
static const float skOmegaMax = 0.75;
// 分子散射天光色度 (线性 sRGB, B归一): 短波主导 + sRGB色域裁剪 → R/G 极低
static const float3 skRayleighTint = float3(0.041, 0.163, 1.0);
// 气溶胶散射色度 (中性微暖雾霭)
static const float3 skAerosolTint = float3(1.0, 0.98, 0.94);
static const float skRayleighGain = 0.877;   // 分子散射亮度增益
static const float skAerosolGain  = 0.30;    // 气溶胶散射亮度增益
static const float skAerosolMulti = 2.5;     // 多散射填充上限 (有界, 饱和于 1+multi)
static const float skPathCap      = 6.5;     // 视线散射路径气团封顶 (地平线大气柱有限)
static const float skSkyGain      = 0.60;    // 辐射→显示标定增益 (ACES/gamma 反解实测晴空图)

// 阳光穿透色: 绝对气团 × 通道化光学厚度
// AM1.5 (正午, 浊0) ≈ (0.94,0.84,0.69) 微暖白; 地平线瑞利极限 ≈ (0.28,0.02,0.00) 橙红
// 旧实现系数 (0.35+0.22·(t-1)) 在 t<0.59 为负 → 大气零衰减/越厚越亮反相 (#2675根修)
// 晨昏饱和外推 (#2524): 色差绕亮度轴放大 1+0.7·duskAmt — 太阳盘/云直射/海面耀斑同源
float3 skSunTransmit(float sunDirY, float turbidity) {
    // 气团封顶 (#2873 风主令#14446③): Kasten-Young 地平线 am≈38, 但散射加权路径的
    // 光学厚度随大气密度指数衰减而饱和; 旧按 am=23 (日仰角1.7°) 纯瑞利消光把 G/B
    // 打到 ≈0.03/0.006 → 低日云层/场景全面过暗「完全不符合现实」。封顶 am≤12
    // (≈地平线散射加权饱和气团) 还原晨昏橙金光束亮度。
    float am = min(skAirMass(sunDirY), 12.0);
    float tm = skTauAerosolEff(turbidity);
    float3 trans = exp(-(skTauRayleigh + tm) * am);
    float duskAmt = 1.0 - smoothstep(0.06, 0.50, sunDirY);
    float lum = dot(trans, float3(0.299, 0.587, 0.114));
    trans = max(lum + (trans - lum) * (1.0 + 0.7 * duskAmt), 0.0);
    // (#2873② 风主令#14506) 光谱单调: 长波透射 ≥ 短波 — 色差放大在极低日把 B 抬到
    // 高于 G (紫调暗日), 物理上瑞利消光随波长单调递减 → 强制 R≥G≥B。
    trans.g = min(trans.g, trans.r);
    trans.b = min(trans.b, trans.g);
    trans *= smoothstep(-0.12, 0.02, sunDirY);   // 太阳落下 → 归零
    return trans;
}

// ---- 太阳视色同源链 (#3028) — 天空日盘与海面耀斑共用同一色相 ----
static const float3 skLumW = float3(0.299, 0.587, 0.114);
float skSunLum(float3 c) { return dot(c, skLumW); }
// #2524 落日目标色相 (原 ps_sky.hlsl duskSunDisc 内联常量, 上迁公共头防漂移)
static const float3 skDuskSunHue = float3(4.2, 0.58, 0.04);
// 晨昏强度 ramp (盘/耀斑同式): 仰角 27°→3° 缓变, 高仰角零变化
float skDuskAmt(float sunY) { return 1.0 - smoothstep(0.06, 0.45, sunY); }
// 太阳视色相 (单位亮度方向): 物理透射色 → 晨昏橙红盘色; 亮度另由消费端按
// skSunLum(trans) 标定 (透射只部分计入亮度, 金色时刻耀斑不过暗 — #2873②)。
float3 skSunViewHue(float sunY, float turbidity) {
    float3 trans = skSunTransmit(sunY, turbidity);
    return lerp(trans / max(skSunLum(trans), 1e-4),
                skDuskSunHue / max(skSunLum(skDuskSunHue), 1e-4),
                skDuskAmt(sunY));
}
// 太阳视色 (含强度): sunColor(灰度直射强度) × 视色相 × 透射亮度弱幂
float3 skSunViewRGB(float3 sunIntensity, float sunY, float turbidity) {
    float3 trans = skSunTransmit(sunY, turbidity);
    // pow(lum,0.35): 消光只弱度影响亮度 (晨昏 lum≈0.23→0.77 / 浓浊 0.12→0.47),
    // 色相仍全量跟随 — 耀斑变橙红而不塌暗
    return sunIntensity * skSunViewHue(sunY, turbidity)
         * pow(max(skSunLum(trans), 1e-4), 0.35);
}

// 天空基底辐射 (单散射场): rd 视线 / sunDir 太阳方向 / turbidity 浑浊度 / moon* 夜间月光
// 垂直梯度由视线气团自然产生 (天顶薄柱→饱和湛蓝, 地平线厚柱→亮淡蓝雾白)
float3 skSkyRadianceImpl(float3 rd, float3 sunDir, float turbidity,
                         float moonLightI, float3 moonCol, bool includeSunProxy) {
    float up = rd.y;
    float sunElev = sunDir.y;
    float dayF = smoothstep(-0.10, 0.14, sunElev);
    float duskF = exp(-abs(sunElev) * 5.5);                 // 晨昏 (太阳近地平线) 峰值
    float twiF = smoothstep(-0.28, -0.02, sunElev) * (1.0 - dayF); // 民用暮光余晖
    float cosSun = dot(rd, sunDir);
    float tm = skTauAerosolEff(turbidity);
    // β̄ = 通道平均总消光 (视线散射列深积分用)
    float beta = (skTauRayleigh.x + skTauRayleigh.y + skTauRayleigh.z) / 3.0 + tm;
    float omega = lerp(skOmegaMin, skOmegaMax, saturate(turbidity / 10.0));

    // ── 白天单散射场 (瑞利蓝 + 气溶胶雾) ──
    float mv = min(skAirMass(up), skPathCap);
    float amS = min(skAirMass(max(sunElev, 0.02)), 12.0);   // 同 skSunTransmit 封顶口径
    // 直射光束/散射点→眼透射均按总消光 (τR+τM) 衰减 — 浑浊→压暗
    // (#12657 旧式散射光源只用 τM·ab 衰减 → 浑浊几乎不压暗 = 增亮根因①)
    float3 inc  = exp(-(skTauRayleigh + tm) * amS);
    float3 midR = exp(-(skTauRayleigh + tm) * (amS + mv) * 0.5);
    // 视线散射列深积分 ∫₀^mv e^{-β̄m}dm = (1-e^{-β̄·mv})/β̄ — 光学厚时饱和,
    // 不再随 τM·mv 线性无界增亮 (#12657 增亮根因②)
    float colM = (1.0 - exp(-beta * mv)) / max(beta, 1e-4);
    float phaseR = 0.75 * (1.0 + cosSun * cosSun);          // Rayleigh 相位
    // 米氏相位与瑞利同约定 p=(1-g²)/(4·denom^1.5) (旧式误乘 4π ≈ 16π
    // 量级膨胀 = #12657 增亮根因③)
    float gM = 0.76;
    float phaseM = (1.0 - gM * gM)
                 / (4.0 * pow(max(1.0 + gM * gM - 2.0 * gM * cosSun, 1e-3), 1.5));
    // 多散射有界填充 (饱和于 1+multi, 不随 τM 线性爆)
    float fill = 1.0 + skAerosolMulti * (1.0 - exp(-beta * mv));
    float sigM = omega * tm;      // 气溶胶散射系数 (吸收份额 1-ω → 压暗)
    // #12672 风主令: 雾霭不得绑定太阳方位 — 多散射各向同性化:
    // τM>0.12 (turb≈5+) 雾幕完全各向同性(全天空均匀灰), 薄霾保留 HG 前向
    // 亮边 (太阳近旁 aureole, 与 ps_sky sunGlow 同源)
    float isoT = saturate(tm / 0.12);
    float phaseV = lerp(phaseM, 1.0, isoT);
    // 瑞利多次散射填充 (有界饱和, 同气溶胶 fill): 厚气团 (低日/地平线) 抬升漫射场
    float rayFill = 1.0 + skRayleighMulti * (1.0 - exp(-beta * mv));
    // (#2873②) 地平 airlight (多次散射幕光): 单散射场在厚气团下随气团塌暗, 背阳
    // 侧地平实测线性仅 ≈(0.06,0.06,0.08) → 天空与远云读作深灰「过于暗淡」; 真实
    // 大气经多次散射在长路径方向保持淡蓝灰幕。有界随视线气团饱和, 洁净空气增益
    // (浊度↑不增亮, 保持 #12657/#12675 语义)。
    float airFill = (1.0 - saturate(turbidity / 6.0)) * (1.0 - exp(-beta * mv * 1.2));
    float3 airlight = float3(0.115, 0.150, 0.245) * airFill * dayF;
    float3 field = skRayleighTint * (inc * midR) * (skRayleighGain * mv * phaseR * rayFill)
                 + skAerosolTint * inc * (skAerosolGain * sigM * colM * phaseV * fill)
                 + airlight;

    // ── 夜间基底 + 晨昏/暮光锚色 (已认可观感保留) ──
    float3 zenNight = float3(0.0022, 0.0045, 0.011);
    float3 horNight = float3(0.010, 0.017, 0.036);
    float3 zenDusk  = float3(0.10, 0.10, 0.26);
    float3 horDusk  = float3(1.00, 0.32, 0.07);   // #2524 晨昏地平线橙红
    float gd = exp(-max(up, 0.0) * 4.5);
    float3 col = lerp(lerp(horNight, zenNight, saturate(up * 3.0)), field, dayF);
    col = lerp(col, lerp(zenDusk, horDusk, gd), duskF * 0.85);
    col = lerp(col, col * 0.55 + float3(0.10, 0.07, 0.12), twiF * 0.5);

    // 环境光和反射使用低频太阳近似；可见天空单独解析日盘和前向辉光。
    if (includeSunProxy) {
        float ang = acos(clamp(cosSun, -1.0, 1.0));
        float mieAmt = lerp(0.25, 1.0, duskF) * lerp(1.0, 1.25, saturate(turbidity / 10.0));
        float3 sunTint = skSunTransmit(sunElev, turbidity);
        float sunDisk = pow(saturate(cosSun), 5120.0) * 1.6;
        float glow = exp(-ang * 60.0) * 0.10
                   + 1.0 / (0.02 + ang * 55.0) * 0.0006;
        col += sunTint * (sunDisk + glow) * mieAmt * dayF * (0.35 + 0.65 * gd);
    }

    // ── 夜间: 月光晕 + 月色天空抬升 ──
    col += moonCol * moonLightI * pow(saturate(cosSun * 0.5 + 0.5), 5.0) *
           0.06 * (1.0 - dayF);

    // ── 地平线下: 收敛到地平线辐射 (海面反射/雾色回退用) ──
    float below = smoothstep(0.0, -0.18, up);
    if (below > 0.0) {
        float mvH = min(skAirMass(0.02), skPathCap);
        float3 hR = exp(-(skTauRayleigh + tm) * (amS + mvH) * 0.5);
        float colH = (1.0 - exp(-beta * mvH)) / max(beta, 1e-4);
        float fillH = 1.0 + skAerosolMulti * (1.0 - exp(-beta * mvH));
        float rayFillH = 1.0 + skRayleighMulti * (1.0 - exp(-beta * mvH));
        float airFillH = (1.0 - saturate(turbidity / 6.0)) * (1.0 - exp(-beta * mvH * 1.2));
        float3 horF = skRayleighTint * (inc * hR) * (skRayleighGain * mvH * phaseR * rayFillH)
                    + skAerosolTint * inc
                      * (skAerosolGain * sigM * colH * phaseV * fillH)
                    + float3(0.115, 0.150, 0.245) * airFillH * dayF;
        col = lerp(col, horF * lerp(0.65, 0.30, saturate(tm / 0.5)), below * 0.85);
    }
    return col * skSkyGain;
}

float3 skSkyRadiance(float3 rd, float3 sunDir, float turbidity,
                     float moonLightI, float3 moonCol) {
    return skSkyRadianceImpl(rd, sunDir, turbidity, moonLightI, moonCol, true);
}

// 天空地平线颜色快捷取用 (海面环境光/雾色/泡沫光照/远云雾化)
// 消费者美术增益按旧辐射标定 → 换物理辐射后同源补偿 (实测亮度比 ≈1.9)
static const float skHorizonAmbGain = 1.9;
float3 skHorizonColor(float3 sunDir, float turbidity, float moonLightI, float3 moonCol) {
    return skSkyRadiance(float3(0.0, 0.02, 1.0), sunDir, turbidity,
                         moonLightI, moonCol) * skHorizonAmbGain;
}


// 双叶 HG 相位 (体积云): 前向 g1 + 后向 g2
float skPhaseHG(float cosT, float g1, float g2, float mixF) {
    float p1 = (1.0 - g1 * g1) / (4.0 * SKY_PI * pow(1.0 + g1 * g1 - 2.0 * g1 * cosT, 1.5));
    float p2 = (1.0 - g2 * g2) / (4.0 * SKY_PI * pow(1.0 + g2 * g2 - 2.0 * g2 * cosT, 1.5));
    return lerp(p1, p2, mixF) * 4.0 * SKY_PI;   // 归一到 O(1)
}

// 单叶 HG 原式 (未归一, k=1/4π; 参考 clouds.glsl L72-75) — (#2873) 体积云
// march (ps_clouds) 与合成端实时重光照 (ps_sky) 共用唯一定义, 双份漂移 =
// 烘焙基与重光照相位不一致 = 云明暗错位
float skHGCloud(float cosT, float g) {
    return 0.0795775 * (1.0 - g * g)
         / pow(1.0 + g * g - 2.0 * g * cosT, 1.5);
}

// 体积云视程标度 (#2873): march 端与合成端远距大气透视必须同一常量
// (旧 haze 只存在于 march 输出, 重光照移到合成端后两侧各自取值会漂移)
static const float skCloudFarKm = 40.0;    // 视程远裁剪
static const float skCloudFadeKm = 36.0;   // (旧线性 fade 基准, 已由 Beer 视程消光取代)

// (#2873 令#14453) 云视程大气透射 — 合成端唯一口径 (主云合成 + god rays 同源):
// 旧线性 fade(dist/skCloudFadeKm)×0.55 只混雾不衰减云自身光 → 掠射远云团
// (穿层路径长, 薄缘直射累积) 比近处受照云更亮 = 「远云上暗下亮不符光照方向」;
// 且与浊度无关 → 浓霾下远云仍锐亮。水平路径消光远强于垂直柱积分:
// base≈0.030/km (能见度 ~30km 量级), aero 把垂直 τM 折算为水平路径消光。
static const float skAerialBaseKm = 0.030;
static const float skAerialAeroKm = 0.35;
float skCloudTrans(float distKm, float turbidity) {
    return exp(-distKm * (skAerialBaseKm + skAerialAeroKm * skTauAerosol(turbidity)));
}

// ----------------------------------------------------------------------------
// 虚拟相机: 图像 UV → 世界射线
// ----------------------------------------------------------------------------
float3 skImageUVToRay(float2 iuv, float horizonV, float fovV, float aspect) {
    float fovH = 2.0 * atan(tan(fovV * 0.5) * max(aspect, 1e-4));
    float yaw = (iuv.x - 0.5) * fovH;
    float pitch = (horizonV - iuv.y) * fovV;
    float cp = cos(pitch);
    return float3(sin(yaw) * cp, sin(pitch), cos(yaw) * cp);
}

// 八面体半球映射 (参考 clayjohn v2 clouds.glsl oct_to_vec3 同源)
// 上半球 (y>0) 无 wrap 情形 — encode/decode 互逆
// #2100 45°Y预旋: wrap 角点 (水平圈穿过方形四角=uv wrap不连续点) 从
// yaw 0/90/180/270 移至 yaw±45/±135 — 相机视野±41.5°外 (旧映射正前方
// 水平圈穿 wrap 点 = bicubic 跨边采样污染 = 屏幕中心竖缝根因)
static const float skOctK = 0.70710678;
float3 skOctDecode(float2 e) {          // uv[0,1]² → 单位方向 (y>0)
    float X = e.x - e.y;
    float Z = e.x + e.y - 1.0;
    float Y = 1.0 - abs(X) - abs(Z);
    float3 r = normalize(float3(X, Y, Z));
    return float3(r.x * skOctK + r.z * skOctK, r.y,
                 -r.x * skOctK + r.z * skOctK);   // 逆旋 -45°
}
float2 skOctEncode(float3 d) {          // 方向 (y>0) → uv[0,1]²
    float3 r = float3(d.x * skOctK - d.z * skOctK, d.y,
                      d.x * skOctK + d.z * skOctK);  // 预旋 +45°
    float s = abs(r.x) + abs(r.y) + abs(r.z);
    float X = r.x / s, Z = r.z / s;
    return float2((X + Z + 1.0) * 0.5, (Z + 1.0 - X) * 0.5);
}

// ACES 近似 (Krzysztof Narkowicz) — #2564 提炼为共享单一事实源:
// sky/ocean pass 内 tonemap 与统一出口合成 (composite_exit_ps) 同常数
float3 skAces(float3 c) {
    return (c * (2.51 * c + 0.03)) / (c * (2.43 * c + 0.59) + 0.14);
}

// 简易色调映射 (线性→显示): 电影感 + 可控曝光
float3 skTonemap(float3 c, float exposure) {
    c *= exposure;
    return pow(saturate(skAces(c)), 1.0 / 2.2);
}

// ── #2564 HDR 出口编码 (供 composite_exit_ps 共享) ──
// 线性(0-1, 10000nit 满量程基准) → SMPTE ST 2084 (PQ)
float skPq(float v) {
    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 4096.0 * 128.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = 2413.0 / 4096.0 * 32.0;
    const float c3 = 2392.0 / 4096.0 * 32.0;
    v = pow(saturate(v), m1);
    return pow((c1 + c2 * v) / (1.0 + c3 * v), m2);
}
// 线性 Rec.709 → Rec.2020 (ITU-R BT.2087 官方709→2020矩阵, 全正系数=709
// 色域⊂2020; 由 XYZ→RGB(2020)·RGB(709)→XYZ 相乘派生)。#2564修正: 原1.6605
// 矩阵实为2020→709反向表(编码端直接矩阵致饱和色负值被PQ钳零=偏紫),
// 与下行 sk2020to709 真互逆配对
float3 sk709to2020(float3 c) {
    return float3(
        0.6274 * c.r + 0.3293 * c.g + 0.0433 * c.b,
        0.0691 * c.r + 0.9195 * c.g + 0.0113 * c.b,
        0.0164 * c.r + 0.0880 * c.g + 0.8956 * c.b);
}
// 线性 Rec.2020 → Rec.709 (BT.2087 官方逆表; #2564 CPU 回读端
// dx11MapStagingToBgra R10G10B10A2 分支与此处常数严格一致 — 单一事实源)
float3 sk2020to709(float3 c) {
    return float3(
        1.6605 * c.r - 0.5876 * c.g - 0.0728 * c.b,
       -0.1246 * c.r + 1.1329 * c.g - 0.0083 * c.b,
       -0.0182 * c.r - 0.1006 * c.g + 1.1187 * c.b);
}

// ----------------------------------------------------------------------------
// 线框 mask 宽羽化 (#9750 十五轮D → #10112 mip 版)
// mask 纹理带全 mip 链 (fx_curve_mask GenerateMips): blur 半径按 UV 换算
// texel 数 → mip 级 (log2), SampleLevel 三线 = 硬件连续 box 滤波, 任意
// 半径平滑无锯齿。旧 9-tap 在宽半径 (edgeFade=1 → 0.08 UV ≈ 82 texel)
// 下采样点间隔 ~40px, 斜边/弯边形状丢失 = 融合档锯齿根因。
// 分辨率运行时自取 (交互期 256 / 最终 1024, 硬编码 1024 会使交互期
// blur 带宽 ×4 误差)。
float skMaskBlur(Texture2D tex, SamplerState smp, float2 uv, float radiusUV) {
    uint w, h, lv;
    tex.GetDimensions(0, w, h, lv);
    float mip = log2(max(radiusUV * (float)w, 1.0));
    return tex.SampleLevel(smp, uv, mip).r;
}

// ----------------------------------------------------------------------------
// 4×4 cubic B-spline 采样 — 双线性硬件 4 次采样精确等价实现
// (Sigg & Hadwiger 2005 "Fast Third-Order Texture Filtering"):
// 权重 w0..w3 两两配对 (w01=w0+w1, w23=w2+w3), 配对内权重比折算为双线性
// 采样偏移 → 每个 1D 方向 2 次采样覆盖 4 texel; 2D 可分离 → 2×2=4 次。
// uvw = 连续 texel 坐标 (texel 中心 = 整数, 即 cduv*dims-0.5), dims = 纹理尺寸。
// 权重→texel 映射沿用原内联实现 (w0..w3 → floor+0..3), 逐位等价替换。
float4 skBspline4x4(Texture2D tex, SamplerState smp, float2 uvw, float2 dims) {
    float2 fl = floor(uvw);
    float2 f = uvw - fl;
    float2 f2 = f * f;
    float2 f3 = f2 * f;
    float4 w = float4(-f3.x + 3.0 * f2.x - 3.0 * f.x + 1.0,
                      3.0 * f3.x - 6.0 * f2.x + 4.0,
                      -3.0 * f3.x + 3.0 * f2.x + 3.0 * f.x + 1.0,
                      f3.x) / 6.0;
    float4 h = float4(-f3.y + 3.0 * f2.y - 3.0 * f.y + 1.0,
                      3.0 * f3.y - 6.0 * f2.y + 4.0,
                      -3.0 * f3.y + 3.0 * f2.y + 3.0 * f.y + 1.0,
                      f3.y) / 6.0;
    float w01 = w.x + w.y, w23 = w.z + w.w;
    float h01 = h.x + h.y, h23 = h.z + h.w;
    // 配对覆盖 (fl+0,fl+1) / (fl+2,fl+3): 偏移 = 配对起点 + 后项权重占比
    float ox0 = (w01 > 1e-8) ? (w.y / w01) : 0.5;
    float ox1 = (w23 > 1e-8) ? (w.w / w23) : 0.5;
    float oy0 = (h01 > 1e-8) ? (h.y / h01) : 0.5;
    float oy1 = (h23 > 1e-8) ? (h.w / h23) : 0.5;
    // texel i 中心 uv = (fl + i + 0.5) / dims
    float2 texel = 1.0 / dims;
    float2 c0 = (fl + 0.5) * texel;   // texel fl 中心
    float4 r = h01 * (w01 * tex.Sample(smp, c0 + float2(ox0,      oy0) * texel)
                    + w23 * tex.Sample(smp, c0 + float2(2.0+ox1,  oy0) * texel))
             + h23 * (w01 * tex.Sample(smp, c0 + float2(ox0,      2.0+oy1) * texel)
                    + w23 * tex.Sample(smp, c0 + float2(2.0+ox1,  2.0+oy1) * texel));
    return r;
}

// 有序抖动去色带
float skDither(float2 px) {
    return skHash12(px + 0.7) - 0.5;
}

#endif // FCC_SKY_COMMON_HLSL
