// (#2820/#13997) 矢量线框上色pass — 多边形解析覆盖(poly_coverage_ps产物R通道)
// → 样式颜色(纯色 或 渐变: 线性/径向多stop表 / 双端色 / 角度), straight over写图层矢量RT。
// 覆盖=覆盖率(解析AA), 颜色全部带alpha通道(风主令#14000: 所有颜色支持透明)。
// 逐曲线调用 → 图层内曲线顺序即遮盖顺序(后者盖前者); 图层间由合成栈序决定。
// (#3040) S2a多stop: 线性/径向支持SVG stop表(≤16, VectorStopsCB)+spreadMethod
// 折叠(pad/reflect/repeat)+径向焦点fx,fy(焦点射线与渐变圆交点规约, SVG 1.1口径)。
// nstops<=1时回退双端lerp(与#2820旧口径逐位一致, fcc自绘曲线零回归)。
cbuffer VectorCB : register(b0) {
    float4 vCol0;    // 起始色 (straight rgba, 0~1); nstops>1时=表外t<0的fallback(=首stop色)
    float4 vCol1;    // 终止色 (straight rgba, 0~1); nstops>1时=表外t>1的fallback(=末stop色)
    float4 vGeom;    // 渐变控制点(RT像素坐标): x=g0.x, y=g0.y, z=g1.x, w=g1.y
    float4 vCtrl;    // x=mode(0线性 1径向 2角度), y=hasGrad(0纯色/1渐变), z=opacity, w=spread(0pad/1reflect/2repeat)
    float4 vFocus;   // x=fx, y=fy(径向焦点RT像素), z=hasFocus(0/1), w=nstops(0/1=双端, 2..16=stop表)
    // (#3406) covTex子域映射(bbox级cov缓存): xy=域左上(RT像素), zw=域宽高(px);
    // zw<=0.5=全域哨兵(走i.uv原口径, 逐位兼容)。缓存covTex只含组bbox区域,
    // 采样坐标=(RT像素-域左上)/域宽高。渐变几何vGeom仍为RT像素域(SV_POSITION)。
    float4 vCovXf;
};
cbuffer VectorStopsCB : register(b1) {
    float4 vStopPos[16];  // x=stop偏移(升序, 0~1), 其余pad
    float4 vStopCol[16];  // stop色(straight rgba)
};
Texture2D covTex : register(t0);       // R通道=覆盖率(0~1)
SamplerState covSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

// (#3040) spreadMethod折叠: 把渐变轴外的t折回[0,1](SVG1.1 §11.2.2)
static float foldSpread(float t, int spread) {
    if (spread == 2) {                        // repeat: 周期1平移
        return frac(t);
    }
    if (spread == 1) {                        // reflect: 周期2偶对称(1-|1-frac折回|)
        float u = frac(t * 0.5) * 2.0;        // ∈[0,2), t<0域同样成立(frac周期化)
        return u <= 1.0 ? u : 2.0 - u;
    }
    return saturate(t);                       // pad: 端stop色延展(=表域钳位)
}

// (#3040) 多stop表插值: t已折叠到[0,1]; 表域外(t<=首stop 或 t>=末stop)取端色(SVG规范),
// 段内线性插值(端色各自带alpha → 透明可渐变)
static float4 sampleStops(float t) {
    int n = (int)vFocus.w;
    if (n <= 1) return float4(-1.0, -1.0, -1.0, -1.0);   // 哨兵: 调用方走双端
    if (t <= vStopPos[0].x) return vStopCol[0];
    for (int i = 1; i < n; ++i) {
        if (t <= vStopPos[i].x) {
            float a = vStopPos[i - 1].x, b = vStopPos[i].x;
            float u = (b > a) ? saturate((t - a) / (b - a)) : 0.0;
            return lerp(vStopCol[i - 1], vStopCol[i], u);
        }
    }
    return vStopCol[n - 1];
}

float4 main(PS_IN i) : SV_Target {
    // (#3406) covTex域选择: vCovXf.zw>0.5=bbox级缓存子域((RT像素-域原点)/域宽高);
    // 否则全域uv(原口径, 逐位兼容 — 共享cov RT路径)。
    float2 cuv = (vCovXf.z > 0.5 || vCovXf.w > 0.5)
                     ? ((i.pos.xy - vCovXf.xy) / vCovXf.zw)
                     : i.uv;
    float cov = covTex.Sample(covSamp, cuv).r;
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
        int spread = (int)vCtrl.w;
        if (mode == 0) {                 // 线性: 点在g0→g1轴上的投影
            t = (len2 > 1e-6) ? dot(p - g0, d) / len2 : 0.0;
            t = foldSpread(t, spread);
        } else if (mode == 1) {          // 径向: 圆心g0半径|g1-g0|; 焦点vFocus
            float len = sqrt(len2);
            if (vFocus.z > 0.5 && len > 1e-6) {
                // (#3040) 焦点径向(SVG 1.1): t=|p-f|/|f→p射线与渐变圆交点-f|。
                // 射线 f+s·dir 与圆|X-g0|=len: s=-b+sqrt(b²-c), b=dot(f-g0,dir),
                // c=dot(f-g0,f-g0)-len²。交点s<=0(焦点退化为反方向)→s取len兜底。
                float2 f = vFocus.xy;
                float2 dir = p - f;
                float pd = length(dir);
                dir = (pd > 1e-6) ? dir / pd : float2(1.0, 0.0);
                float2 cd = f - g0;
                float b = dot(cd, dir);
                float c = dot(cd, cd) - len * len;
                float disc = b * b - c;
                float s = (disc > 0.0) ? (-b + sqrt(disc)) : len;
                s = max(s, 1e-6);
                t = (pd > 1e-6) ? pd / s : 0.0;
            } else {
                t = (len > 1e-6) ? length(p - g0) / len : 0.0;
            }
            t = foldSpread(t, spread);
        } else {                         // 角度: g0为心, g0→g1为0°, 顺时针归一(fcc画笔渐变, 无stops/spread)
            float2 v = p - g0;
            // (#2858) 相对角必须环绕归一到(-π,π]: 两atan2差值域[-2π,2π]不经
            // 归一时在atan2自身分支线(水平向左φ=±π)跳变2π → saturate钳位产生
            // 恒为水平的硬接缝(与两控制点连线无关)。归一后接缝仅落在g0→g1
            // 连线的反向延长线上(锥形渐变固有wrap边)。
            float rel = atan2(v.y, v.x) - atan2(d.y, d.x);
            rel = atan2(sin(rel), cos(rel));
            t = (rel + 3.14159265) / 6.28318531;
            t = saturate(t);
        }
    }
    // (#3040) 取色: stop表(线性/径向+n>=2) / 双端lerp(角度模式或无表)
    float4 c;
    int mode = (int)vCtrl.x;
    if (vCtrl.y > 0.5 && mode != 2 && vFocus.w > 1.5) {
        c = sampleStops(t);
    } else {
        c = lerp(vCol0, vCol1, saturate(t));
    }
    float a = clamp(c.a * alpha, 0.0, 1.0);
    // (#2878/#3208) 输出straight色(rgb=满强度, a=覆盖) + 固定管线SRC_ALPHA/
    // INV_SRC_ALPHA混合写入 → 矢量RT落盘内容=rgb*a=**premul域**(render_backend.h
    // renderMesh premulSample=2铁证: 显示端premul直出)。消费端约束: composite_tex
    // (srcPremul=1)/blur_ps(premulIn=1)/svg_displace_ps均为premul域端到端;
    // 任何把本RT当straight消费(rgb再乘a)的链路=半透明区cov²暗化(#3208根修)。
    return float4(c.rgb, a);   // straight输出(写入经SRC_ALPHA blend=RT premul)
}
