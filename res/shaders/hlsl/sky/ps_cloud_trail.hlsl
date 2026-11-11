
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
//   ② R 年龄包络 (二十轮根修 差分比形式): 0-550s 平台 → 550-750s 渐落 0
//      (750s 完全消散, 与粗细/帧率无关; 湍流扰动=每帧复合乘法是"5秒消散"
//      真凶已删, 纹理由 march 侧云噪声 n 调制承担); G=τdiss 愈合+10s
//   ③ 消散湍流扰动: 噪声纹理调制 (0.55 地板不蚀幅), 坐标取风平流**随动
//      系** (图案贴随云带同漂 = 充分体现风速风向且无带缘抖动)
//   ④ stamps: 平台核 (0.5r 内恒幅并集连续无串珠) 沉积 per 距离;
//      R 幅上限=|滑条| / G≡1 (驱散全额=完全穿透云层); stamp 处年龄清零
// ============================================================================
Texture2D srcT : register(t0);
SamplerState sampTrail : register(s0);   // drawQuadSub s0=LINEAR CLAMP

cbuffer CB : register(b0) {
    float4 r0;           // x=decayR(生成带τband·disQ) y=decayG(空洞愈合τdiss)
                         // z=pad(十五轮起未用) w=ampCap(R 幅上限)
    float4 r1;           // x=stamp数, y=R消散速度(十三轮 0.33), zw=pad
    float4 r2;           // xy=风平流uv偏移(本帧), z=湍流时间(s,wrap512), w=帧dt
    float4 splats[32];   // 种子线: xy=worldXZ, z=radius_m, w=strength(带符号)
};

struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    static const float kTex = 1.0 / 2048.0;   // 场 texel 步长 (2048²)
    static const float kFormS = 1.0;          // (保留: G 残尾门控)
    static const float kLifeS = 10.0;         // G 硬归零时限 (秒)
    float2 xz = i.uv * 81920.0 - 40960.0;     // 本 texel 世界坐标
    // ① 风平流回采: R=生成幅 G=驱散幅 B=生成年龄 A=驱散年龄
    float2 base = i.uv - r2.xy;
    float4 s0 = srcT.Sample(sampTrail, base);
    float2 age = s0.ba + r2.w;                // 自身年龄逐帧步进
    float2 v = s0.rg;
    // ② (十五轮已删: 波前输运/成形窗) — stamp 直接按目标半径加粗 (CPU 端
    //    splats.z=带半径目标); 场只做: 风平流→包络/愈合→湍流纹理→生命周期
    // ③ 幅度演化 (二十轮根修: 消散5秒真凶 = ③b湍流每帧乘0.775复合 → τ≈3.4s,
    //    包络从未生效; 且包络/hard-zero 每帧相乘也是复合衰减):
    //    R: 年龄包络差分比 env(age)/env(age-dt) = 精确单次施加 — 0-22s
    //    平台 → 22-30s 渐落 0 (**30s 完全消散** 设计需求, 与粗细/帧率无关);
    //    湍流纹理由 march 侧云噪声 n 调制承担 (bandFloor 0.35+0.65n),
    //    场端不再每帧乘性扰动
    //    G: τdiss 指数愈合 (dt-exp 正确逐帧形式) + 10s hard-zero 同差分比
    v.y *= r0.y;
    // #2663二十二轮 (风主令: 轨迹云被驱散后不应恢复): G 高度永久削减 R —
    // 旧版仅 march 端 (1-tr.g) 临时压制, G 愈合 (τdiss+10s 硬零)后 R 仍在
    // = 带复活"快速恢复"; 天气云不受影响 (R≡0 处无生成幅可恢复, G 愈合
    // = 云洞自然弥合语义保留)
    v.x *= 1.0 - v.y;
    float envA = smoothstep(30.0, 22.0, age.x);
    float envP = smoothstep(30.0, 22.0, age.x - r2.w);
    v.x *= envA / max(envP, 1e-4);
    float gzA = 1.0 - smoothstep(kLifeS * 0.92, kLifeS, age.y);
    float gzP = 1.0 - smoothstep(kLifeS * 0.92, kLifeS, age.y - r2.w);
    v.y *= gzA / max(gzP, 1e-4);
    // ⑤ 种子线 stamps (宽平台核: 0.8r 内恒幅并集连续, 外 0.2r 平滑降至 0;
    //    旧 0.5r 平台+0.5r 稠密间距在竖直快速划动/远距投影下段间留缝 =
    //    等距横条串珠 (w2_23-06-52/w2_23-20-40.png); 十八轮: 间距 0.2r +
    //    平台 0.8r + 32 stamps = 4× 冗余并集恒连续; 生成=+ / 驱散=−;
    //    stamp 处年龄清零)
    [loop] for (int m = 0; m < 32; m++) {
        if ((float)m >= r1.x) break;
        float4 s = splats[m];
        if (s.z <= 0.0) continue;
        float dist = length(xz - s.xy);
        if (dist >= s.z) continue;
        // #2673 (闪烁根修R3): 旧羽化=0.2r (中细滑条下 20-40m < 1 texel 40m)
        // 点采样在网格上混叠 — 邻 texel 值随 stamp 亚 texel 相位剧烈变化 =
        // 场边缘沸腾。羽化下限 2.5 texel (100m) 且钳 ≤r (种子细线域不塌平台)
        float wF = min(max(0.2 * s.z, 100.0), s.z);
        float f = 1.0 - smoothstep(s.z - wF, s.z, dist);
        if (s.w > 0.0) { v.x += f * s.w; age.x = 0.0; }
        else           { v.y += f * (-s.w); age.y = 0.0; }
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
