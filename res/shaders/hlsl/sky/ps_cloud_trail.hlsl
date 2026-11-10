
// ============================================================================
// ps_cloud_trail.hlsl — #2663 云层轨迹交互场更新 pass (ping-pong 全屏)
//
// 输入 t0 = src 场 (RGBA16F: R=生成幅 [0,1] / G=驱散幅 [0,1]
//                   B=生成幅年龄(s) / A=驱散幅年龄(s)) → 输出 RT = dst 场
// 域: 世界 XZ ±40.96km (farKm=40 上限) → uv = (xz+40960)/81920; 2048²=40m/texel
//
// #2663十二轮 (风主令#12590/紧急): 删除形态学膨胀 (max 外扩=块状"打补丁"),
// 改**渐扩半径环带输运** (连续插值采样, 无方向形态学):
//   ① 风平流: 采样域随云风偏移 → 航迹粘滞云介质随风漂移
//   ② 环带输运: 血缘年龄 <kFormS(1s) 的源才外喂; 采样半径 r= L·age/formS
//      随血缘年龄线性增长, 幅值向 8方向环带均值连续混合 (向高侧全幅=波前
//      外推 / 向低侧 0.25=软化不塌芯, 有界稳定); 波前到达处年龄继承最亮源
//      (血缘传播, 空 texel 陈旧年龄不熄火) → 细线种子 1s 内光滑长成半径 L;
//      源年龄 ≥kFormS 门控归零 → **扩散彻底停止** (不再外扩)
//   ③ 生命周期: stamp 处年龄清零; 出成形窗立刻纯消散: τband 衰减 + 湍流
//      噪声侵蚀 (wisps 碎裂扰动); 年龄 ≥kLifeS(10s) 幅度硬归零
//   ④ 驱散 (G): 沉积全额强度 (不乘 |滑条|) → 饱和 1 = 完全穿透云层;
//      |滑条| 只控驱散半径; 愈合 τdiss; 同 10s 硬归零
//   ⑤ 种子线 stamps: 无限细软核, 强度=min(1,间距/2r)·amp (喷涂 per 距离,
//      鼠标速度/帧率无关); R 幅上限=|滑条| / G≡1
// ============================================================================
Texture2D srcT : register(t0);
SamplerState sampTrail : register(s0);   // drawQuadSub s0=LINEAR CLAMP

cbuffer CB : register(b0) {
    float4 r0;           // x=decayR(生成带τband) y=decayG(空洞愈合τdiss)
                         // z=bandR(带半径目标 texel) w=ampCap(R 幅上限)
    float4 r1;           // x=stamp数, yzw=pad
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
    // ② 连续波前输运 (源新鲜度门控 + 年龄血缘传播, 十二轮定稿):
    //    每帧步长 = L·dt/formS (~1.8 texel/帧 → 1s 内连续推进 L 后停止);
    //    大步跳传(半径=L 的环带采样)会 2 秒瞬移爆染全场 — 已根除;
    //    输运值 = best·0.9+avg·0.1 (近保幅; 纯均值稀释 1/8 带长不起来)
    if (r0.z > 0.5) {
        float rr = max(r0.z * r2.w / kFormS, 0.75);
        float2 acc = 0.0;                     // 环带幅值和
        float4 best = 0.0;                    // x=maxR,y=maxG,z=其年龄b,w=其年龄a
        [unroll] for (int k = 0; k < 4; k++) {
            float2 dir = (k == 0) ? float2(1, 0)
                      : (k == 1) ? float2(0.7071, 0.7071)
                      : (k == 2) ? float2(0, 1) : float2(-0.7071, 0.7071);
            float2 off = dir * (rr * kTex);
            float4 sp = srcT.Sample(sampTrail, base + off);
            acc += sp.rg;
            if (sp.r > best.x) { best.x = sp.r; best.z = sp.b; }
            if (sp.g > best.y) { best.y = sp.g; best.w = sp.a; }
            sp = srcT.Sample(sampTrail, base - off);
            acc += sp.rg;
            if (sp.r > best.x) { best.x = sp.r; best.z = sp.b; }
            if (sp.g > best.y) { best.y = sp.g; best.w = sp.a; }
        }
        float2 avg = acc / 8.0;
        // 源新鲜度门控: 最亮源年龄 ≥成形窗 → 不再外喂 (扩散彻底停止)
        float2 srcGate = 1.0 - smoothstep(kFormS * 0.8, kFormS, best.zw);
        float2 up = best.xy * 0.9 + avg * 0.1;
        float2 gain = srcGate * max(up - v, 0.0) * (1.0 - exp(-r2.w * 30.0));
        v += gain;
        // 波前到达 → 年龄血缘继承 (最亮源年龄+本帧步进; 空 texel 不熄火)
        if (gain.x > 1e-4) age.x = min(age.x, best.z + r2.w);
        if (gain.y > 1e-4) age.y = min(age.y, best.w + r2.w);
    }
    // ③ 幅度衰减: R=航迹带 τband / G=空洞愈合 τdiss
    v *= float2(r0.x, r0.y);
    // ③b 消散湍流 (风主令: 消散要有扰动效果): 年龄出成形窗**立即**渐起
    //     双尺度动画噪声侵蚀 → 带体碎裂成 wisps 渐散 (非均匀淡出)
    float tg = smoothstep(kFormS, kFormS * 2.5, age.x);
    if (tg > 0.001 && v.x > 0.0) {
        float2 flow = float2(r2.z * 38.0, -r2.z * 27.0);   // 湍流图案慢漂
        float tb = tNoise(xz * (1.0 / 320.0) + flow * (1.0 / 320.0)) * 0.65
                 + tNoise(xz * (1.0 / 110.0) - flow * (1.35 / 110.0)) * 0.35;
        v.x -= v.x * tg * (0.35 + 0.65 * tb) * 0.85 * r2.w;
    }
    // ③c 生命周期硬限: 年龄 ≥10s 幅度归零 (生成带完全消散/空洞确定闭合)
    v *= 1.0 - smoothstep(kLifeS * 0.92, kLifeS, age);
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
