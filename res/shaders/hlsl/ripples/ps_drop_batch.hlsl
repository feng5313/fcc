
// #2514 低特效批处理 — 落点注入 PS。单 quad 全幅 (vs_top_left), PS 逐槽判定:
// 本像素落在槽落点 SDF 影响域 (nd≤3) → 负高斯叠加 (数学与 ps_drop.hlsl 逐字
// 一致); 全部槽域外 → 基础采样原值写回。nd>3 时 exp(-9)≈1.2e-4×strength ≈ 0
// → 判定跳过 = 数学字节等效 (只是不算), 省全幅区 ALU; 读/写带宽与全幅路径
// 等量 (单 draw 全输出 = ping-pong 协议与现状一致, #2511 bbox 局部写拼接伪影
// 根因排除)。多槽同像素命中 → 同步叠加 = 逐注入 swap 链的批处理等价。
// dropCount=0 → 循环全 break → 纯原值写回 (空批安全形态)。
cbuffer CB : register(b0) {   // CBDropBatch (Dynamic, C++侧布局镜像)
    struct { float2 dropUV; float radiusX; float radiusY; float strength; float2 segEnd; float _pad; } drops[32];
};
cbuffer CBFlags : register(b1) {   // CBFlags (Dynamic)
    int dropCount;   // 本批注入数 (0=空批)
    float3 pad0;
};
Texture2D tex : register(t0);
SamplerState samp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
float4 main(PS_IN i) : SV_Target {
    int n = (int)(dropCount + 0.5);
    float4 info = tex.Sample(samp, i.uv);   // 基础采样 (原值写回)
    // 常量 trip(32) 全展开 + 运行时 break — drops[k] 编译期静态索引
    for (int k = 0; k < 32; k++) {
        if (k >= n) break;
        // 轨迹落点支持线段 — 点到线段 SDF 距离的负高斯 (与 ps_drop.hlsl 一致);
        // segEnd==dropUV 退化为单点: click/雨滴/声场/微风等点注入路径行为不变
        float2 r = max(float2(drops[k].radiusX, drops[k].radiusY), float2(1e-5, 1e-5));
        float2 pa = i.uv - drops[k].dropUV;
        float2 ba = drops[k].segEnd - drops[k].dropUV;
        float h = clamp(dot(pa, ba) / max(dot(ba, ba), 1e-12), 0.0, 1.0);
        // 负高斯凹陷 (sigma必须=1.0, 约束见 ps_drop.hlsl 注释):
        // nd>3 处 exp(-9)≈1.2e-4 → 影响域外字节等效跳过
        float nd = length((pa - ba * h) / r);
        if (nd > 3.0) continue;
        float drop = -exp(-1.0 * nd * nd);
        info.r += drop * drops[k].strength;
    }
    return info;
}
