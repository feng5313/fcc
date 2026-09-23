
cbuffer CB : register(b0) {
    float2 delta;       // delta.x=X步长, delta.y=Y步长 (各向异性: p=1时 deltaY=8*deltaX → 波纹8:1)
    float damp;
    float heightDamp;   // #1644: 高度耗散 0<hd≤1 (0.999=稳态; 1=关闭)
};
Texture2D tex : register(t0);
SamplerState samp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
float4 main(PS_IN i) : SV_Target {
    float4 info = tex.Sample(samp, i.uv);
    float2 dx = float2(delta.x, 0);
    float2 dy = float2(0, delta.y);

    // 9-point isotropic stencil (Mehrstellenverfahren):
    //   cardinal(N,S,E,W) weight 4/20=0.20 each; diagonal(NE,NW,SE,SW) weight 1/20=0.05 each
    //   总和 4×0.20 + 4×0.05 = 1.0 → 正确归一化
    //   对角采样打破方形网格各向异性 → 点脉冲也呈圆形扩散 (非菱形/棋盘)
    float cardinal = (
        tex.Sample(samp, i.uv - dx).r +
        tex.Sample(samp, i.uv - dy).r +
        tex.Sample(samp, i.uv + dx).r +
        tex.Sample(samp, i.uv + dy).r
    );
    float diagonal = (
        tex.Sample(samp, i.uv - dx - dy).r +
        tex.Sample(samp, i.uv + dx - dy).r +
        tex.Sample(samp, i.uv - dx + dy).r +
        tex.Sample(samp, i.uv + dx + dy).r
    );
    float average = (4.0 * cardinal + diagonal) / 20.0;

    info.g += (average - info.r) * 2.0;
    info.g *= damp;
    info.r += info.g;
    // #1644: 高度耗散 — 修复长时间运行驻波/直流堆积
    // 数学根因: damp 只衰减速度 g, 对"高度偏移"无效(静止高度 v=0 不受 damp 影响)。
    // 雨滴落下为负高斯凹陷(准直流), damp^∞ 无法消除 → 凹坑越积越多 → 满屏密集细小波纹。
    // 修复: 每步 h *= heightDamp, 高度以 (1-hd) 指数耗散, 与速度阻尼正交:
    //   动态波纹(交流, h≈0 附近振荡)几乎不受影响 — 仿真验证波环仅末期衰 ~15%;
    //   准直流/驻波分量按 e^(-(1-hd)t) 消散, 稳态 mean|h|≈注入/耗散 平衡(仿真 0.055 vs 无修复 0.6)。
    // CPU 端 (dx11_ripples.cpp updateSim) 保证: damp=1(vfxD=0"永不衰减")时 hd 仍有下限。
    info.r *= heightDamp;
    return info;
}
