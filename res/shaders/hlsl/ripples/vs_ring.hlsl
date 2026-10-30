
// #2514 环形波带 VS — 每波一条环带 triangle strip (内rIn/外rOut), 波间退化三角形桥
// SV_VertexID 程序化 (无 VB/IA); b1 = CBWaveBatch (z/w=线性半径 texel)
// 输出与 vs_top_left 同域: NDC + TEXCOORD0 (高度场 uv; v 向下 → NDC y 翻转)
// PS 直接复用 ps_update.hlsl (8-tap 传播) — 光栅器只对环带内像素产生 PS 调用,
// 即"每波只更新其环带像素"的光栅级实现 (#2514 风主令: 环形=更新范围本身)
cbuffer CBRing : register(b1) {
    float resF;        // 高度场分辨率
    float waveCount;   // 活跃波数
    float2 _padR;
    struct { float2 cuv; float2 rInRout; } rings[32];  // cuv=中心(uv), rInRout=内/外半径(texel)
};
struct VS_OUT { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
#define SEG 48
#define VPW (SEG * 2 + 4)   // 每波顶点: 环带96 + 尾部退化桥4 (95,95,0,0)
VS_OUT main(uint vid : SV_VertexID) {
    VS_OUT o;
    uint w = vid / VPW;            // 波索引 (Draw count = VPW*n, 无越界)
    uint k = vid - w * VPW;
    uint kk = k;
    if (k >= SEG * 2) {            // 退化桥区: 95,95,0,0 (与下波段0/段1拼退化三角形)
        uint t = k - SEG * 2;
        kk = (t < 2) ? (SEG * 2 - 1) : 0;
    }
    uint seg = kk >> 1;
    float outer = (kk & 1) ? 1.0 : 0.0;
    float ang = seg * (6.28318530718 / SEG);
    float ca = cos(ang), sa = sin(ang);
    float2 c = rings[w].cuv;
    float r = outer ? rings[w].rInRout.y : rings[w].rInRout.x;
    float2 pUV = c + float2(ca, sa) * r / resF;   // 高度场 uv
    o.uv = pUV;
    o.pos = float4(pUV.x * 2.0 - 1.0, 1.0 - 2.0 * pUV.y, 0.0, 1.0);
    return o;
}
