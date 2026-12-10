// (#3199) SVG feTurbulence + feDisplacementMap 像素域位移还原 pass —
// fur 毛绒密度根修: feDisplacementMap 规范语义 = 结果像素 p 处采样源位图
// p + scale·(noise(p·freq) - 0.5)(X/Y 各取噪声独立通道), 浏览器实现 =
// SourceGraphic 先光栅化成位图再按噪声场逐像素位移重采样。旧几何域近似
// (采样点坐标扰动 + 细分上限)受 cov 边数预算约束欠采样 ≈ 3.3×(噪声半周期
// 0.9px vs 细分步长 3px)=毛刺折线化稀疏根因(#3196 cap 4×/段); 本 pass 在
// 像素域连续采样噪声场, 毛绒密度达浏览器水平且 cov 边数零增长。
// 噪声 = value noise fBm, 与 CPU 几何兜底 furHash2/furValueNoise2 逐位同式
// 同 seed(shader 未就绪期兜底渲染图案一致)。
// (#3204) 噪声坐标 = filter userSpace, 且 SMIL transform 改变引用元素
// user space = 噪声场随组旋转/缩放(精确还原svg动画数据语义): 对 RT 像素 p
// 先逆回动画前用户画布域 u = A·(p/ss + origin) + t, q = u·freq。调用方传
// 逆矩阵 invA(2x2, 画布px域)与预折算偏置 invBias=(A·origin+t)·freq; 恒等
// 仿射时 invA=I/invBias=origin·freq 与旧平移口径逐位一致(offAnim 特例)。
// scissor(zw>0)限域: fur 位移只在形状 bbox+pad 内可见, GPU 只跑该区域。
cbuffer DisplaceCB : register(b0) {
    float4 dP0;   // x=freq/ss(RT像素域噪声频率) y=amp=scale×ss(RT像素域振幅) z=seed w=octaves
    float4 dP1;   // invA 2x2 行主序(x=A00 y=A01 z=A10 w=A11, 画布px域)
    float4 dP2;   // x=invBiasX y=invBiasY z=texW w=texH (源RT尺寸; 采样uv换算分母)
    float4 dP3;   // scissor bbox RT像素(x0,y0,x1,y1); x1<=x0=全槽
};
Texture2D srcTex : register(t0);
SamplerState srcSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float dHash2(float xi, float yi, float sd) {
    float s = sin(xi * 127.1 + yi * 311.7 + sd * 74.7) * 43758.5453;
    return s - floor(s);
}
float dVNoise(float x, float y, float sd) {
    float xi = floor(x), yi = floor(y), xf = x - xi, yf = y - yi;
    xf = xf * xf * (3.0 - 2.0 * xf);   // smoothstep(与CPU furValueNoise2同式)
    yf = yf * yf * (3.0 - 2.0 * yf);
    float a = dHash2(xi, yi, sd),       b = dHash2(xi + 1.0, yi, sd);
    float c = dHash2(xi, yi + 1.0, sd), d = dHash2(xi + 1.0, yi + 1.0, sd);
    return a + (b - a) * xf + (c - a) * yf + (a - b - c + d) * xf * yf;
}
// 双通道 fBm(X/Y=feTurbulence R/G通道语义; octave序列与CPU furDisplace逐位同)
void dFbm2(float2 p, float sd, int oct, out float n1, out float n2) {
    n1 = 0.0; n2 = 0.0;
    float w = 0.0, fm = 1.0;
    [loop] for (int o = 0; o < 5; o++) {
        if (o >= oct) break;
        float wgt = (o == 0) ? 1.0 : 0.5;
        n1 += dVNoise(p.x * fm + o * 7.7, p.y * fm + o * 3.1, sd) * wgt;
        n2 += dVNoise(p.x * fm + o * 3.3, p.y * fm + o * 9.7, sd + 19.19) * wgt;
        w += wgt;
        fm *= 2.0;
    }
    n1 /= w;
    n2 /= w;
}

float4 main(PS_IN i) : SV_Target {
    float freq = dP0.x;
    float amp = dP0.y;
    float sd = dP0.z;
    int oct = (int)dP0.w;
    float2 p = i.pos.xy;   // 目标RT像素坐标(1:1同尺寸pass)
    if (dP3.z > dP3.x && (p.x < dP3.x || p.x > dP3.z ||
                          p.y < dP3.y || p.y > dP3.w))
        discard;           // (#3204) scissor限域外原样输出(经blend无影响区直透)
    // 噪声输入 = invA·(p/ss + origin) + t, ×freq (动画仿射逆回 user space)
    float2 q = float2(dP1.x * p.x + dP1.y * p.y,
                      dP1.z * p.x + dP1.w * p.y) * freq + dP2.xy;
    float n1, n2;
    dFbm2(q, sd, oct, n1, n2);
    float2 suv = (p + float2(n1 - 0.5, n2 - 0.5) * amp) / dP2.zw;
    return srcTex.Sample(srcSamp, suv);   // premul域采样直出(clamp寻址=域外透明→边缘羽化同浏览器; feDisplacementMap浏览器=premul域滤波)
}
