
// ============================================================================
// ps_cloud_trail_gen.hlsl — (#2870 风主令#14435) 生成链场更新 pass (78aed96
// 原式恢复, ping-pong 全屏) — 生成云效果基准 = 78aed96838854a419b1dce88
// 8d22a2b17a199592 (风主确认正确)。驱散链走 ps_cloud_trail.hlsl (9dc0 视线域),
// 本场只承担生成 (G/A 通道空转 — 驱散 stamp 不写本场)。
//
// 输入 t0 = src 场 (RGBA16F: R=生成幅 [0,1] / G=空转
//                   B=生成幅年龄(s) / A=空转) → 输出 RT = dst 场
// 域: 世界 XZ ±40.96km (farKm=40 上限) → uv = (xz+40960)/81920; 1024²=80m/texel
// (#3322: 生成链场降为 1024² — 写-only 无采样点, 见 dx11_sky.cpp kTrailAuxRes)
//   ① 风平流: 采样域随云风偏移 (×0.6 与云 march 同值) → 航迹与云层同速漂移
//   ② R 年龄包络 (差分比): 0-22s 平台 → 22-30s 渐落 0 (#2765: 年龄轴×k=
//      evolve/0.1, k=0 恒平台永不消散)
//   ③ 消散湍流扰动: 噪声纹理调制 (0.55 地板), 坐标取风平流随动系
//   ④ stamps: 平台核 (0.8r 内恒幅并集连续无串珠) 沉积 per 距离;
//      R 幅上限=|滑条|; stamp 处年龄清零
// ============================================================================
Texture2D srcT : register(t0);
SamplerState sampTrail : register(s0);   // drawQuadSub s0=LINEAR CLAMP

cbuffer CB : register(b0) {
    float4 r0;           // x=dissK(生成带消散速度系数=云演化/0.1, 0=永不
                         //    消散/1=当前速度) y=decayG(空转, 填同值保布局)
                         // z=pad w=ampCap(R 幅上限)
    float4 r1;           // x=生成stamp数, y=半径场stamp数(本场不消费), zw=pad
    float4 r2;           // xy=风平流uv偏移(本帧, 世界XZ域), z=湍流时间(s,wrap512),
                         // w=帧dt
    float4 splatsGen[32];   // 生成: xy=worldXZ(层中交点), z=radius_m, w=+1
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
    float2 xz = i.uv * 81920.0 - 40960.0;     // 本 texel 世界坐标 (uv 域, 分辨率无关)
    // ① 风平流回采: R=生成幅 B=生成年龄 (G/A 空转)
    float2 base = i.uv - r2.xy;
    float4 s0 = srcT.Sample(sampTrail, base);
    float2 age = s0.ba + r2.w;                // 自身年龄逐帧步进
    float2 v = s0.rg;
    // ② R 年龄包络差分比 env(age)/env(age-dt) = 精确单次施加 — 0-22s
    //    平台 → 22-30s 渐落 0 (30s 完全消散, 与粗细/帧率无关)
    float envA = smoothstep(30.0, 22.0, age.x * r0.x);
    float envP = smoothstep(30.0, 22.0, (age.x - r2.w) * r0.x);
    v.x *= envA / max(envP, 1e-4);
    // ③b 消散湍流扰动 (k=0 永不消散硬语义: 整体跳过)
    float tgA = (r0.x > 0.001) ? smoothstep(1.0, 4.0, age.x) : 0.0;
    if (tgA > 0.001 && v.x > 0.0) {
        float2 xzA = base * 81920.0 - 40960.0;    // 材料随动坐标 (含风平流)
        float ca = 0.0122715 * r2.z;              // 2π/512·t — wrap 连续圆周
        float cp = 0.0122715 * (r2.z - r2.w);
        float2 flN = float2(cos(ca), sin(ca)) * 46.65;
        float2 flP = float2(cos(cp), sin(cp)) * 46.65;
        float tbN = tNoise(xzA * (1.0 / 320.0) + flN * (1.0 / 320.0)) * 0.65
                  + tNoise(xzA * (1.0 / 110.0) - flN * (1.35 / 110.0)) * 0.35;
        float tbP = tNoise(xzA * (1.0 / 320.0) + flP * (1.0 / 320.0)) * 0.65
                  + tNoise(xzA * (1.0 / 110.0) - flP * (1.35 / 110.0)) * 0.35;
        float tgP = smoothstep(1.0, 4.0, age.x - r2.w);
        v.x *= lerp(1.0, 0.55 + 0.45 * tbN, tgA)
             / max(lerp(1.0, 0.55 + 0.45 * tbP, tgP), 1e-4);
    }
    // ④ 生成 stamps (宽平台核: 0.8r 内恒幅并集连续无串珠; max 并集;
    //    生成链 stamp 恒 w=+1 → 只写 R, stamp 处年龄清零)
    [loop] for (int m = 0; m < 32; m++) {
        if ((float)m >= r1.x) break;
        float4 s = splatsGen[m];
        if (s.z <= 0.0 || s.w <= 0.0) continue;
        float dist = length(xz - s.xy);
        if (dist >= s.z) continue;
        float rr = max(s.z, 100.0);
        float f = 1.0 - smoothstep(0.0, rr, dist);
        v.x = max(v.x, f * s.w);
        age.x = 0.0;
    }
    // ⑤ 幅上限: R≡1.0 (场幅与|滑条|无关 — |v|只控粗细半径)
    v.x = min(v.x, 1.0);
    v.y = 0.0;   // 生成场 G/A 空转 (驱散走 9dc0 驱散场)
    age.y = 0.0;
    if (v.x < 0.004) v.x = 0.0;             // 残尾清零 (消散确定收敛)
    age = min(age, 800.0);  // 16F 精度防漂 (800 > 包络终点 750s)
    return float4(saturate(v), age);
}
