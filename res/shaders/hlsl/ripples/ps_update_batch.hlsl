
// #2514 低特效批处理 — 波动方程传播 PS。单 quad 全幅 (vs_top_left), PS 逐槽
// 环带并集判定: 任一槽 r∈[rInner,rOuter] → 完整 stencil 一次 (数学与
// ps_update.hlsl 逐字一致 — stencil 与槽无关, 槽只决定"是否需要更新");
// 全部槽 miss (并集外=可见阈值以下, #2511 标定) → 基础采样原值写回。
// 并集外省 8-tap 邻域采样+ALU; 单 draw 全输出 = ping-pong 协议与全幅路径
// 一致 (#2511 拼接伪影根因排除)。槽循环常量 trip(32)+运行时 break = fxc
// 全展开静态索引 (cbuffer struct 数组不支持动态索引 — waves 是 float4 数组
// 亦按静态展开最稳)。非低档/海洋(WRAP回卷)路径不走本 shader (原路径字节等效)。
cbuffer CB : register(b0) {   // CBUpdate 布局 (与 ps_update.hlsl/C++侧一致)
    float2 delta;       // delta.x=X步长, delta.y=Y步长 (各向异性: p=1时deltaY=8*deltaX → 波纹8:1)
    float damp;
    float heightDamp;   // 高度耗散 0<hd≤1 (0.999=稳态; 1=关闭)
    float2 _pad;
};
cbuffer CBBatch : register(b1) {   // CBWaveBatch (Dynamic, C++侧布局镜像)
    float resF;        // 高度场边长 (texel) — 环带判定 texel 单位
    float waveCount;   // 活跃槽数 (0 → 全像素原值输出)
    float2 pad0;
    float4 waves[32];  // xy=域中心HF UV, z=rOuterTexel²(波前+margin), w=rInnerTexel²(可见期环内界)
};
Texture2D tex : register(t0);
SamplerState samp : register(s0);   // CLAMP (批处理门已排除海洋/WRAP)
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
float4 main(PS_IN i) : SV_Target {
    float4 info = tex.Sample(samp, i.uv);   // 基础采样必做 (原值写回/环带判定)
    int n = (int)(waveCount + 0.5);
    bool inBand = false;
    // 常量 trip(32) 全展开 + 运行时 break — waves[k] 编译期静态索引;
    // 槽 z/w 存 rOuter²/rInner² (CPU 预平方) — 判定全程无 sqrt
    [unroll]
    for (int k = 0; k < 32; k++) {
        if (k >= n) break;
        float2 d = (i.uv - waves[k].xy) * resF;
        float r2 = d.x * d.x + d.y * d.y;
        // 环带=闭区间[rInner,rOuter]: rOuter含margin(帧内传播+stencil邻域),
        // rInner=max(0, rOuter−ws×264) 可见期标定 — 年轻波 rInner=0 → 全圆盘
        // = ps_update.hlsl 字节等效路径
        if (r2 <= waves[k].z && r2 >= waves[k].w) { inBand = true; break; }
    }
    if (!inBand) return info;   // 环带并集外 → 原值写回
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
    // 高度耗散 (与 ps_update.hlsl 一致): damp 只衰减速度 g, 静止高度偏移
    // (准直流)需每步 h *= heightDamp 指数耗散
    info.r *= heightDamp;
    return info;
}
