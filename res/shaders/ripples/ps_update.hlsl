
cbuffer CB : register(b0) {
    float2 delta;       // delta.x=X步长, delta.y=Y步长 (各向异性: p=1时 deltaY=8*deltaX → 波纹8:1)
    float damp;
    float _pad;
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
    return info;
}
