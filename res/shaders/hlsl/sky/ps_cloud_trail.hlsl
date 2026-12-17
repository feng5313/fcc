
// ============================================================================
// ps_cloud_trail.hlsl — #2663 云层轨迹交互场更新 pass (ping-pong 全屏)
//
// 输入 t0 = src 场 (RGBA16F: R=生成幅 [0,1] / G=驱散幅 [0,1]
//                   B=生成幅年龄(s) / A=驱散幅年龄(s)) → 输出 RT = dst 场
// 域: 世界 XZ ±40.96km (farKm=40 上限) → uv = (xz+40960)/81920; 2048²=40m/texel
//
// #2663十五轮 (风主令#12604): **去除种子→目标带生长过程** — stamp 直接按
// 目标比例加粗 (CPU 端 splats.z = 带半径目标 = |滑条|×图宽/4 该处世界米);
// 场演化只剩:
//   ① 风平流: 采样域随云风偏移 (×0.6 与云 march 同值) → 航迹与云层同速漂移
//   ② R 年龄包络 (二十轮根修 差分比形式): 0-22s 平台 → 22-30s 渐落 0
//      (750s 完全消散, 与粗细/帧率无关; 二十轮同时误删③b场端湍流并移交
//      march 端云噪声 n — #2676 已恢复场端原设计, 见③b); G=τdiss 愈合+10s
//      #2765 (风主令#13529): 消散速度与云演化(r0.x=k=evolve/0.1)线性相关 —
//      年龄轴×k → 消散窗 22-30s/k: k=0 恒平台永不消散 / k=1 当前速度
//   ③ 消散湍流扰动: 噪声纹理调制 (0.55 地板不蚀幅), 坐标取风平流**随动
//      系** (图案贴随云带同漂 = 充分体现风速风向且无带缘抖动)
//   ④ stamps: 平台核 (0.5r 内恒幅并集连续无串珠) 沉积 per 距离;
//      R 幅上限=|滑条| / G≡1 (驱散全额=完全穿透云层); stamp 处年龄清零
// ============================================================================
#include "hlsl/common/sky_common.hlsl"
Texture2D srcT : register(t0);
SamplerState sampTrail : register(s0);   // drawQuadSub s0=LINEAR CLAMP

cbuffer CB : register(b0) {
    float4 r0;           // x=dissK(生成带消散速度系数=云演化/0.1, #2765: 0=永不
                         //    消散/1=当前速度) y=decayG(空洞愈合τdiss)
                         //    z=pad(未用) w=ampCap(R 幅上限)
    float4 r1;           // x=stamp数, y=云层中面高度(m)
    float4 r2;           // xy=本帧世界风移(m), z=湍流时间(s,wrap512), w=帧dt
    float4 splats[32];   // 种子线: xy=场坐标(视线与参考面交点 xz), z=方位向半轴_m,
                         // w=strength(带符号: +生成/−驱散)
    float4 splatsAx[32]; // #2851 等角圆盘径向界: xy=径向单位向量(自相机向外),
                         // z=θ−δ 外向半轴_m, w=θ+δ 内向半轴_m (投影非线性→不对称)
};

struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

// 消散湍流噪声 (十六轮原设计: 2D 值噪声双八度; hash→双线性→smooth fade)
float tHash(float2 p) {
    return frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453);
}
float tNoise(float2 p) {
    float2 ip = floor(p), f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = tHash(ip);
    float b = tHash(ip + float2(1.0, 0.0));
    float c = tHash(ip + float2(0.0, 1.0));
    float d = tHash(ip + float2(1.0, 1.0));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

static const float kTrailRes = 2048.0;
static const float kTexelM = 81920.0 / kTrailRes;

// Superbee 限制斜率：极值处归零，避免反复平流抹平细云带或产生过冲。
float4 trailSlope(float4 l, float4 r) {
    float4 a = abs(l), b = abs(r);
    return (l * r > 0.0) ? sign(l) * min(2.0 * min(a, b), max(a, b)) : 0.0;
}

float4 trailAdvect1D(float4 a, float4 b, float4 c, float4 d, float f) {
    float4 delta = c - b;
    float4 slopeDiff = trailSlope(b - a, delta) - trailSlope(delta, d - c);
    return lerp(b, c, f) + 0.5 * f * (1.0 - f) * slopeDiff;
}

// 方向场反解单位视线，在云层中面逆风回溯，再投影回方向场。
float2 trailBackstep(float2 xz) {
    float2 q = xz / skTrailRefH();
    float k = skTrailRefK();
    float rSq = dot(q, q);
    if (rSq * k * k >= 1.0 || r1.y <= 0.0) return 0.0;
    float y = (sqrt(1.0 + (1.0 - k * k) * rSq) - k * rSq) / (1.0 + rSq);
    float2 prev = q * (y + k) - r2.xy * (y / r1.y);
    return (skTrailRayC(float3(prev.x, y, prev.y)) - xz) / kTexelM;
}

// 幅度按两个轴依次平流；年龄只由本通道非空的源纹素贡献。
float2 advectTrail(float2 uv, float2 back, bool hole) {
    float2 f = frac(back);
    float2 center = uv + (floor(back) + 0.5) / kTrailRes;
    // Gather 的分量顺序为左下、右下、右上、左上。
    float4 tl = hole ? srcT.GatherGreen(sampTrail, center, int2(-1, -1)) : srcT.GatherRed(sampTrail, center, int2(-1, -1));
    float4 tr = hole ? srcT.GatherGreen(sampTrail, center, int2( 1, -1)) : srcT.GatherRed(sampTrail, center, int2( 1, -1));
    float4 bl = hole ? srcT.GatherGreen(sampTrail, center, int2(-1,  1)) : srcT.GatherRed(sampTrail, center, int2(-1,  1));
    float4 br = hole ? srcT.GatherGreen(sampTrail, center, int2( 1,  1)) : srcT.GatherRed(sampTrail, center, int2( 1,  1));
    float4 b = float4(tl.zy, bl.zy);
    float4 c = float4(tr.wx, br.wx);
    float4 rows = trailAdvect1D(float4(tl.wx, bl.wx), b, c, float4(tr.zy, br.zy), f.x);
    float amp = trailAdvect1D(rows.xxxx, rows.yyyy, rows.zzzz, rows.wwww, f.y).x;
    float4 ages = hole ? srcT.GatherAlpha(sampTrail, center) : srcT.GatherBlue(sampTrail, center);
    float4 weights = float4(b.z, c.z, c.y, b.y) * float4(1.0 - f.x, f.x, f.x, 1.0 - f.x)
                   * float4(f.y, f.y, 1.0 - f.y, 1.0 - f.y);
    return float2(amp, dot(weights, ages) / max(dot(weights, 1.0), 1e-7));
}

float4 main(PS_IN i) : SV_Target {
    static const float kFormS = 1.0;          // (保留: G 残尾门控)
    static const float kLifeS = 10.0;         // G 硬归零时限 (秒)
    float2 xz = i.uv * 81920.0 - 40960.0;     // 本 texel 世界坐标
    // ① 风平流回采: R=生成幅 G=驱散幅 B=生成年龄 A=驱散年龄
    float2 back = any(r2.xy != 0.0) ? trailBackstep(xz) : 0.0;
    float2 base = i.uv + back / kTrailRes;
    float4 s0 = srcT.SampleLevel(sampTrail, base, 0);
    [branch] if (s0.r > 0.0 && any(back != 0.0))
        s0.rb = advectTrail(i.uv, back, false);
    [branch] if (s0.g > 0.0 && any(back != 0.0))
        s0.ga = advectTrail(i.uv, back, true);
    float2 age = s0.ba + r2.w;                // 自身年龄逐帧步进
    float2 v = s0.rg;
    // ② (十五轮已删: 波前输运/成形窗) — stamp 直接按目标半径加粗 (CPU 端
    //    splats.z=带半径目标); 场只做: 风平流→包络/愈合→湍流纹理→生命周期
    // ③ 幅度演化 (二十轮根修: 消散5秒真凶 = ③b湍流每帧乘0.775复合 → τ≈3.4s,
    //    包络从未生效; 且包络/hard-zero 每帧相乘也是复合衰减):
    //    R: 年龄包络差分比 env(age)/env(age-dt) = 精确单次施加 — 0-22s
    //    平台 → 22-30s 渐落 0 (**30s 完全消散** 设计需求, 与粗细/帧率无关);
    //    湍流纹理由 ③b 场端随动值噪声承担 (差分比单次施加; 二十轮误用
    //    march 端云噪声 n 调制 bandFloor = 洋葱圈纹根源, 已撤)
    //    G: τdiss 指数愈合 (dt-exp 正确逐帧形式) + 10s hard-zero 同差分比
    v.y *= r0.y;
    // #2663二十二轮 (风主令: 轨迹云被驱散后不应恢复): G 高度永久削减 R —
    // 旧版仅 march 端 (1-tr.g) 临时压制, G 愈合 (τdiss+10s 硬零)后 R 仍在
    // = 带复活"快速恢复"; 天气云不受影响 (R≡0 处无生成幅可恢复, G 愈合
    // = 云洞自然弥合语义保留)。
    // #2730 (#13326): 只削减**比空洞更旧**的材质 — 空洞之后沉积的新笔迹
    // (age.x < age.y) 不被残留 G 逐帧吃掉, 否则驱散通道内短时间内无法再次生成。
    if (age.x > age.y) v.x *= 1.0 - v.y;
    // #2765 (风主令#13529): 生成带消散速度 = r0.x (k=云演化/0.1, CPU 填) 线性
    // 缩放包络年龄轴 → 消散窗 22-30s/k; k=0 恒处平台 (env≡1) = 永不消散;
    // k=1 (云演化默认 0.1) 与旧版完全一致; 差分比 prev 项同步 ×k 保持帧率无关
    float envA = smoothstep(30.0, 22.0, age.x * r0.x);
    float envP = smoothstep(30.0, 22.0, (age.x - r2.w) * r0.x);
    v.x *= envA / max(envP, 1e-4);
    float gzA = 1.0 - smoothstep(kLifeS * 0.92, kLifeS, age.y);
    float gzP = 1.0 - smoothstep(kLifeS * 0.92, kLifeS, age.y - r2.w);
    v.y *= gzA / max(gzP, 1e-4);
    // ③b 消散湍流扰动 (#2676 恢复十六轮原设计 + 根治两缺陷):
    // #2765二轮 (风主令#13531): k=0(云演化0)永不消散硬语义 — 湍流侵蚀整体
    // 跳过 (E2E 实测: 差分比在风平流下 xzA 逐帧变化致 telescope 断裂 =
    // 每帧复合衰减 τ≈16s, "演化0也快速消散"主因); k>0 保留翻涌侵蚀
    float tgA = (r0.x > 0.001) ? smoothstep(1.0, 4.0, age.x) : 0.0;
    if (tgA > 0.001 && v.x > 0.0) {
        float2 xzA = base * 81920.0 - 40960.0;    // 材料随动坐标 (含风平流)
        float ca = 0.0122715 * r2.z;              // 2π/512·t — wrap 连续圆周
        float cp = 0.0122715 * (r2.z - r2.w);
        float2 flN = float2(cos(ca), sin(ca)) * 46.65;   // |(38,-27)| 十六轮速率
        float2 flP = float2(cos(cp), sin(cp)) * 46.65;
        float tbN = tNoise(xzA * (1.0 / 320.0) + flN * (1.0 / 320.0)) * 0.65
                  + tNoise(xzA * (1.0 / 110.0) - flN * (1.35 / 110.0)) * 0.35;
        float tbP = tNoise(xzA * (1.0 / 320.0) + flP * (1.0 / 320.0)) * 0.65
                  + tNoise(xzA * (1.0 / 110.0) - flP * (1.35 / 110.0)) * 0.35;
        float tgP = smoothstep(1.0, 4.0, age.x - r2.w);
        v.x *= lerp(1.0, 0.55 + 0.45 * tbN, tgA)
             / max(lerp(1.0, 0.55 + 0.45 * tbP, tgP), 1e-4);
    }
    // ⑤ 种子线 stamps (#2851: 足迹 = **屏幕等角圆盘** 在参考面上的像。CPU 按该
    //    视线仰角 θ 把角半径 δ 精确换算成径向不对称半轴 (θ−δ 向外、θ+δ 向内 —
    //    投影非线性, 对称椭圆会在低仰角超覆盖 ~1.4×), 方位向半轴 = δ·horiz。
    //    max 并集 = 连续无串珠; 生成=+ / 驱散=−; stamp 处年龄清零)
    [loop] for (int m = 0; m < 32; m++) {
        if ((float)m >= r1.x) break;
        float4 s = splats[m];
        if (s.z <= 0.0) continue;
        float4 ax = splatsAx[m];                 // xy=径向单位, z=外向半轴, w=内向半轴
        // 生成核从中心到外缘至少覆盖两个纹素，保证斜线各方向都有过渡样本。
        if (s.w > 0.0) {
            s.z = max(s.z, 2.0 * kTexelM);
            ax.zw = max(ax.zw, 2.0 * kTexelM);
        }
        float2 d = xz - s.xy;
        float du = dot(d, ax.xy);                     // 径向分量 ( outward + )
        float dv = dot(d, float2(-ax.xy.y, ax.xy.x)); // 方位向分量
        // 鼠标驱散强度为 -2。保持 2*(1-smoothstep(0,1,d)) 的半幅半径，
        // 让短轴过渡带至少跨两个纹素，避免细笔刷采成二值阶梯。
        bool disperse = s.w == -2.0;
        const float mid = 0.673648;
        float minor = min(s.z, min(ax.z, ax.w));
        float feather = max(1.0 - mid, kTexelM / max(minor, kTexelM));
        float extent = disperse ? mid + feather : 1.0;
        if (du > ax.z * extent || du < -ax.w * extent || abs(dv) > s.z * extent) continue;
        // 归一化椭圆等效距离 (0=中心, 1=壁) → 径向剖面
        float t = (du >= 0.0) ? du / max(ax.z, 1e-3) : -du / max(ax.w, 1e-3);
        float tv = dv / max(s.z, 1e-3);
        float dist = sqrt(t * t + tv * tv);
        if (dist >= extent) continue;
        // #2730: 沉积改 **max 并集** (非累加) — 场值 = 到轨迹中心线的径向剖面
        //   (中心1/壁0), 一次划过即成形; march 端占据度 skTrailBrush(tr.r) 是真
        //   归一径向剖面, 不再被累加幅稀释
        float f = 1.0 - smoothstep(0.0, 1.0, dist);
        if (s.w > 0.0) { v.x = max(v.x, f * s.w); age.x = 0.0; }
        else {
            float hole = disperse ? 1.0 - smoothstep(mid - feather, mid + feather, dist)
                                  : f * (-s.w);
            v.y = max(v.y, hole);
            age.y = 0.0;
        }
    }
    // ⑥ 幅上限: R≡1.0 (二十一轮: 场幅与|滑条|无关 — |v|只控粗细半径;
    //    旧 min(v,|v|) 使细带初始幅度低, 任何衰减先把它压到 march 可见
    //    阈值下 = "越细消散越快"根因; 现细带粗带同幅同寿命, 30s 包络统一)
    //    / G≡1.0 全额饱和 (驱散完全穿透云层)
    v.x = min(v.x, 1.0);
    v.y = min(v.y, 1.0);
    if (v.x < 0.004) v.x = 0.0;             // 残尾清零 (消散确定收敛)
    if (v.y < 0.004 && age.y > kFormS) v.y = 0.0;
    age = min(age, 800.0);  // 16F 精度防漂 (800 > 包络终点 750s; 16F@800 步长0.5 足分辨 550-750 窗)
    return float4(saturate(v), age);
}
