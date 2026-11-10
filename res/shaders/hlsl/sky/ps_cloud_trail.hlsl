
// ============================================================================
// ps_cloud_trail.hlsl — #2663 云层轨迹交互场更新 pass (ping-pong 全屏)
//
// 输入 t0 = src 场 (RGBA16F: R=生成幅 [0,1] / G=驱散幅 [0,1]
//                   B=生成幅年龄(s) / A=驱散幅年龄(s)) → 输出 RT = dst 场
// 域: 世界 XZ ±40.96km (farKm=40 上限) → uv = (xz+40960)/81920; 2048²=40m/texel
//
// #2663十五轮 (风主令#12604): **去除种子→目标带生长过程** — stamp 直接按
// 目标比例加粗 (CPU 端 splats.z = 带半径目标 = |滑条|×图宽/2 该处世界米);
// 场演化只剩:
//   ① 风平流: 采样域随云风偏移 → 航迹粘滞云介质随风漂移
//   ② τ 衰减: R=τband·disQ (τ_eff≈16s, 渐渐消散) / G=τdiss (空洞愈合)
//   ③ 消散湍流: 年龄 >1s 渐起双尺度动画噪声侵蚀 → wisps 碎裂扰动
//      (速率同 ×disQ 放慢); R 硬归零固定 30s (完全消散) / G=10s
//   ④ stamps: 沉积 per 距离 (强度=min(1,间距/2r)·amp, 速度/帧率无关);
//      R 幅上限=|滑条| / G≡1 (驱散全额=完全穿透云层, |滑条|只控半径);
//      stamp 处年龄清零
// ============================================================================
Texture2D srcT : register(t0);
SamplerState sampTrail : register(s0);   // drawQuadSub s0=LINEAR CLAMP

cbuffer CB : register(b0) {
    float4 r0;           // x=decayR(生成带τband·disQ) y=decayG(空洞愈合τdiss)
                         // z=pad(十五轮起未用) w=ampCap(R 幅上限)
    float4 r1;           // x=stamp数, y=R消散速度(十三轮 0.33), zw=pad
    float4 r2;           // xy=风平流uv偏移(本帧), z=湍流时间(s,wrap512), w=帧dt
    float4 splats[16];   // 种子线: xy=worldXZ, z=radius_m, w=strength(带符号)
};

struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

// 消散湍流噪声 (2D 值噪声双八度; hash→双线性→smooth fade)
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

float4 main(PS_IN i) : SV_Target {
    static const float kTex = 1.0 / 2048.0;   // 场 texel 步长 (2048²)
    static const float kFormS = 1.0;          // 成形窗 (秒): ≤1s 后停止扩散
    static const float kLifeS = 10.0;         // 完全消散硬限 (秒)
    float2 xz = i.uv * 81920.0 - 40960.0;     // 本 texel 世界坐标
    // ① 风平流回采: R=生成幅 G=驱散幅 B=生成年龄 A=驱散年龄
    float2 base = i.uv - r2.xy;
    float4 s0 = srcT.Sample(sampTrail, base);
    float2 age = s0.ba + r2.w;                // 自身年龄逐帧步进
    float2 v = s0.rg;
    // ② (十五轮已删: 波前输运/成形窗) — stamp 直接按目标半径加粗 (CPU 端
    //    splats.z=带半径目标); 场只做: 风平流→包络/愈合→湍流纹理→生命周期
    // ③ 幅度演化 (十六轮, 风主令#12604③④):
    //    R(生成带): 无 exp 衰减 — 年龄包络 smoothstep(30,22,age): 0-22s 平台
    //    (任意 |滑条| 粗细的带同期可见 — 旧 exp+幅度侵蚀使细带提前跌破
    //    可见阈值 = "细带消散快"根因) + 末段 22→30s 渐落到 0 = **30s 完全
    //    消散** (终点与粗细无关)
    //    G(驱散空洞): τdiss 指数愈合 + 10s 硬归零
    v.y *= r0.y;
    v.x *= smoothstep(30.0, 22.0, age.x);
    // ③b 消散湍流扰动 (十六轮改): 噪声**纹理调制** (0.55 地板, 不再侵蚀
    //    幅度); 图案坐标取**风平流随动系** (base 域=与场内容同漂) — 旧
    //    世界固定坐标下带缘扫过静态噪声 = 顺风向头部抖动根因; 随动后
    //    图案贴随云带, 仅内部翻涌 + 动画漂移 = 扰动感且充分考虑风速风向
    //    (风速越大场漂越快, 图案同步随动)
    float tg = smoothstep(1.0, 4.0, age.x);
    if (tg > 0.001 && v.x > 0.0) {
        float2 xzA = base * 81920.0 - 40960.0;   // 材料随动坐标 (含风平流)
        float2 flow = float2(r2.z * 38.0, -r2.z * 27.0);
        float tb = tNoise(xzA * (1.0 / 320.0) + flow * (1.0 / 320.0)) * 0.65
                 + tNoise(xzA * (1.0 / 110.0) - flow * (1.35 / 110.0)) * 0.35;
        v.x *= lerp(1.0, 0.55 + 0.45 * tb, tg);
    }
    // ③c G 生命周期硬限 10s (R 由包络 30s 收敛, 无需另设)
    v.y *= 1.0 - smoothstep(kLifeS * 0.92, kLifeS, age.y);
    // ⑤ 种子线 stamps (无限细软核: 线性衰减平方, 边界 C¹; 生成=+ / 驱散=−;
    //    stamp 处年龄清零 = 成形窗从头起算)
    [loop] for (int m = 0; m < 16; m++) {
        if ((float)m >= r1.x) break;
        float4 s = splats[m];
        if (s.z <= 0.0) continue;
        float f = saturate(1.0 - length(xz - s.xy) / s.z);
        if (f <= 0.0) continue;
        f = f * f;
        if (s.w > 0.0) { v.x += f * s.w; age.x = 0.0; }
        else           { v.y += f * (-s.w); age.y = 0.0; }
    }
    // ⑥ 幅上限: R=|滑条| (渐渐爬升不超, 0.01≈不见/1.0浓) / G≡1.0 全额饱和
    //    (驱散完全穿透云层, |滑条|只控半径)
    v.x = min(v.x, r0.w);
    v.y = min(v.y, 1.0);
    if (v.x < 0.004) v.x = 0.0;             // 残尾清零 (消散确定收敛)
    if (v.y < 0.004 && age.y > kFormS) v.y = 0.0;
    age = min(age, 16.0);                   // 16F 精度防漂 (16 > life 10)
    return float4(saturate(v), age);
}
