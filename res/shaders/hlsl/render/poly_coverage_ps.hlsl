// (#2741④) 多边形解析覆盖光栅化pass — 精确梯形面积闭式积分+绕组累积,
// 与CPU版rasterizePolygonCoverage逐位同数学(#2531高质量alpha抗锯齿)。
// GPU per-pixel直接对全边求和(数学上恒等于CPU的差分前缀+穿越列积分和):
// 列k覆盖 = Σ_edge d·∫clamp(x(τ)-k,0,1)dτ·h, 闭式原像 H(v)=∫clamp(z,0,1)dz。
// 边完全在列左侧时积分=h(自动含CPU的deltaBuf全左差分区), 数学精确无采样。
// 输出: dstRT(RGBA8)的R通道=coverage(0~1), 直写无混合; CPU侧回读R→选区mask。
// 边数据走StructuredBuffer(t0) — 常量缓冲64KB上限仅容4095边, 复杂线框
// (一笔画字形曲线CR采样后轻易数千边)曾因此被拒=eraseMask全0=绘制无效果。
// (#3040) ③fill-rule: pCtrl.w=fillRule(0=nonzero绕组数 / 1=evenodd奇偶)。
// nonzero=|winding|钳位(旧口径); evenodd=缠绕数mod2奇偶(三角波
// min(fmod(a,2),2-fmod(a,2)): 整数绕组域=奇内偶外, AA边缘=连续过渡,
// 双绕组叠区(奇+奇=偶)与SVG1.1 §11.3 even-odd逐位一致)。
// (#3092) GPU仿射支持: pXf2.y>0.5 且 pXf2.z==magic(0xFC5A) 时, 边端点先施加
// 2D仿射(画布px→RT px复合矩阵, 动画变换+区域映射一次合成)再积分 — 静态几何
// 缓存于画布域, 动画播放零CPU重物化。magic守卫: 旧exe只写16B ctrl(容量
// 扩容前)/热重载混跑窗口下 pXf 读到未定义内存时按恒等处理, 不产生随机仿射。
cbuffer PolyCB : register(b0) {
    float4 pCtrl;         // x=canvasW, y=canvasH, z=edgeCount, w=fillRule(0nonzero/1evenodd)
    float4 pXf0;          // 仿射 (a, b, c, d): x' = a*x + c*y + e; y' = b*x + d*y + f
    float4 pXf1;          // (e, f, useXf, magic=0xFC5A)
};
StructuredBuffer<float4> pEdges : register(t0);  // 每边: (px, py, qx, qy)
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

// clamp(z,0,1)的原函数: v<=0→0, 0<v<1→v²/2, v>=1→v-1/2
float hInt(float v) {
    if (v <= 0.0) return 0.0;
    if (v >= 1.0) return v - 0.5;
    return 0.5 * v * v;
}

float4 main(PS_IN i) : SV_Target {
    int rowY = (int)i.pos.y;
    float rowTop = (float)rowY, rowBot = rowTop + 1.0;
    float k = floor(i.pos.x);   // 像素列(CPU版k=整数列索引, clamp(x-k,0,1))
    float cov = 0.0;
    int n = (int)pCtrl.z;
    // (#3092) 仿射生效判定(magic守卫, 见CB声明注释): 常量展开零额外开销
    const bool xfOn = (pXf1.z > 0.5) && (abs(pXf1.w - 64602.0) < 0.5);   // 0xFC5A=64602
    [loop]
    for (int e = 0; e < n; e++) {
        float py = pEdges[e].y, qy = pEdges[e].w;
        float px = pEdges[e].x, qx = pEdges[e].z;
        if (xfOn) {
            float tx = px * pXf0.x + py * pXf0.z + pXf1.x;
            float ty = px * pXf0.y + py * pXf0.w + pXf1.y;
            px = tx; py = ty;
            tx = qx * pXf0.x + qy * pXf0.z + pXf1.x;
            ty = qx * pXf0.y + qy * pXf0.w + pXf1.y;
            qx = tx; qy = ty;
        }
        if (py == qy) continue;
        float d = (qy > py) ? 1.0 : -1.0;
        // 边段与该行的交(裁剪), 方向无关取[segTop,segBot]
        float segTop = max(min(py, qy), rowTop);
        float segBot = min(max(py, qy), rowBot);
        if (segBot <= segTop) continue;
        float invDy = 1.0 / (qy - py);
        float x0 = px + (qx - px) * (segTop - py) * invDy;
        float x1 = px + (qx - px) * (segBot - py) * invDy;
        float h = segBot - segTop;
        float v0 = x0 - k, v1 = x1 - k;
        float dv = v1 - v0;
        float avg = (abs(dv) < 1e-6)
            ? clamp((v0 + v1) * 0.5, 0.0, 1.0)
            : (hInt(v1) - hInt(v0)) / dv;
        cov += d * h * avg;
    }
    // 绕组累积: 内部|winding|=1(任意绕向), 外部=0; abs使逆时针多边形
    // (用户反向绘制/图层镜像翻转)与顺时针同语义 — saturate(负)=空mask bug。
    // (#3040) fillRule=1(even-odd): 缠绕数奇偶, 三角波连续化(AA边缘平滑,
    // 绕组2叠区=偶=外=0)。fillRule=0(nonzero)=|winding|(旧口径逐位不变)。
    float cover;
    if (pCtrl.w > 0.5) {
        float a = abs(cov);
        float m = fmod(a, 2.0);
        cover = min(m, 2.0 - m);
    } else {
        cover = abs(cov);
    }
    // 数值噪声防护(与CPU版u8量化+clamp等价)
    return float4(saturate(cover), 0.0, 0.0, 1.0);
}
