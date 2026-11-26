// (#2820/#13997) 矢量线框上色pass — 多边形解析覆盖(poly_coverage_ps产物R通道)
// → 样式颜色(纯色 或 双端色渐变: 线性/径向/角度), premul over 累加写图层矢量RT。
// 覆盖=覆盖率(解析AA), 颜色全部带alpha通道(风主令#14000: 所有颜色支持透明)。
// 逐曲线调用 → 图层内曲线顺序即遮盖顺序(后者盖前者); 图层间由合成栈序决定。
cbuffer VectorCB : register(b0) {
    float4 vCol0;    // 起始色 (straight rgba, 0~1)
    float4 vCol1;    // 终止色 (straight rgba, 0~1)
    float4 vGeom;    // 渐变控制点(RT像素坐标): x=g0.x, y=g0.y, z=g1.x, w=g1.y
    float4 vCtrl;    // x=mode(0线性 1径向 2角度), y=hasGrad(0纯色/1渐变), z=opacity, w=pad
};
Texture2D covTex : register(t0);       // R通道=覆盖率(0~1)
SamplerState covSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    float cov = covTex.Sample(covSamp, i.uv).r;
    float alpha = cov * vCtrl.z;
    if (alpha <= 0.0) return float4(0.0, 0.0, 0.0, 0.0);

    // 渐变参数t(0~1): 沿两控制点定义的轴/半径/角度
    float t = 0.0;
    if (vCtrl.y > 0.5) {
        float2 p = i.pos.xy;
        float2 g0 = vGeom.xy, g1 = vGeom.zw;
        float2 d = g1 - g0;
        float len2 = dot(d, d);
        int mode = (int)vCtrl.x;
        if (mode == 0) {                 // 线性: 点在g0→g1轴上的投影
            t = (len2 > 1e-6) ? dot(p - g0, d) / len2 : 0.0;
        } else if (mode == 1) {          // 径向: 到g0距离 / |g1-g0|
            float len = sqrt(len2);
            t = (len > 1e-6) ? length(p - g0) / len : 0.0;
        } else {                         // 角度: g0为心, g0→g1为0°, 顺时针归一化
            float2 v = p - g0;
            // (#2858) 相对角必须环绕归一到(-π,π]: 两atan2差值域[-2π,2π]不经
            // 归一时在atan2自身分支线(水平向左φ=±π)跳变2π → saturate钳位产生
            // 恒为水平的硬接缝(与两控制点连线无关)。归一后接缝仅落在g0→g1
            // 连线的反向延长线上(锥形渐变固有wrap边)。
            float rel = atan2(v.y, v.x) - atan2(d.y, d.x);
            rel = atan2(sin(rel), cos(rel));
            t = (rel + 3.14159265) / 6.28318531;
        }
        t = saturate(t);
    }
    // lerp 在两端色间取色与alpha(端色各自带alpha → 透明可渐变)
    float4 c = lerp(vCol0, vCol1, t);
    float a = clamp(c.a * alpha, 0.0, 1.0);
    // (#2878) straight输出(rgb=满强度色, a=覆盖): 矢量RT约定=straight
    // (消费端ps.hlsl premulSample逐texel rgb*a采样/erase_tex/composite_tex
    // 同约定)。旧premul输出被straight采样二次乘a=半透明边界cov²暗化
    // (边线与填充交界黑线根因)。
    return float4(c.rgb, a);   // straight (blend: SRC_ALPHA / INV_SRC_ALPHA)
}
