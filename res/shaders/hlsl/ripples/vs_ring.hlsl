
// #2514 环形波带 VS — 每波一条环带 triangle strip (内rIn/外rOut), 波间退化三角形桥
// SV_VertexID 程序化 (无 VB/IA); b1 = CBWaveBatch (z/w=线性半径 texel)
// 输出与 vs_top_left 同域: NDC + TEXCOORD0 (高度场 uv; v 向下 → NDC y 翻转)
// PS 直接复用 ps_update.hlsl (8-tap 传播) — 光栅器只对环带内像素产生 PS 调用,
// 即"每波只更新其环带像素"的光栅级实现 (#2514 风主令: 环形=更新范围本身)
// (#2514 风主令#11787) 投影模式: pad0[0]>0.5 = 渲染 strip pass — pUV(HF圆)经
// imageToHf逆链+imageUVToScreenUV 投到屏幕 (与 ps_render 采样链精确互逆),
// TEXCOORD0 输出=屏幕uv (ps_render plain 采样坐标); 几何带 ±1texel bilinear
// 余量 = 全覆盖高度场非零像素集 (边缘1texel双线性拉入像素 PS 输出=plain 无害)
cbuffer CBRing : register(b1) {
    float resF;        // 高度场分辨率
    float waveCount;   // 活跃波数
    float2 _padR;      // x = screenMode flag (cpp CBWaveBatch.pad0[0], #2514)
    struct { float2 cuv; float2 rInRout; float4 _xtra; } rings[32];  // cuv=中心(uv), rInRout=内/外半径(texel); _xtra=age/σ/str(PS消费, #2514)
};
// CBRender 前 64B 镜像 (投影链参数; cpp 绑 s_cb = 与 PS b0 同缓冲, #2514)
cbuffer CBProj : register(b2) {
    float2 delta;          // 0
    float2 containerRatio; // 8
    float perturbance;     // 16
    float useMask;         // 20
    float2 imageCenter;    // 24
    float2 imageDisp;      // 32
    float2 cosSin;         // 40
    float perspective;     // 48
    float aspect;          // 52
    float2 screenSize;     // 56
};
struct VS_OUT { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
#define SEG 48
#define VPW (SEG * 2 + 4)   // 每波顶点: 环带96 + 尾部退化桥4 (95,95,0,0)

float2 imageUVToScreenUV(float2 iuv) {   // 与 ps_render.hlsl 同式 (参数=CBRender b2)
    float2 local = (iuv - 0.5) * imageDisp;
    float2 sp = imageCenter + float2(
        cosSin.x * local.x - cosSin.y * local.y,
        cosSin.y * local.x + cosSin.x * local.y);
    return sp / max(screenSize, float2(1, 1));
}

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
    float rIn = rings[w].rInRout.x, rOut = rings[w].rInRout.y;
    if (_padR.x > 0.5) {           // 渲染投影模式: 带缘±1texel余量 (bilinear覆盖闭合)
        rOut += 1.0;
        rIn = (rIn >= 1.0) ? (rIn - 1.0) : 0.0;
    }
    float r = outer ? rOut : rIn;
    float2 pUV = c + float2(ca, sa) * r / resF;   // 高度场 uv
    if (_padR.x > 0.5) {
        // HF → 图片UV (imageToHf 逆: 竖图 hf=(u*asp,v); 横图 hf=(u,v/asp)) → 屏幕uv
        float asp = max(aspect, 1e-4);
        float2 iuv = (asp < 1.0) ? float2(pUV.x / asp, pUV.y)
                                 : float2(pUV.x, pUV.y * asp);
        float2 su = imageUVToScreenUV(iuv);
        o.uv = su;                                   // ps_render plain 采样坐标 = 屏幕uv
        o.pos = float4(su.x * 2.0 - 1.0, 1.0 - 2.0 * su.y, 0.0, 1.0);
    } else {
        o.uv = pUV;
        o.pos = float4(pUV.x * 2.0 - 1.0, 1.0 - 2.0 * pUV.y, 0.0, 1.0);
    }
    return o;
}
