// ============================================================================
// 自动匹配轮廓 — 语义分数融合 pass (#2272 数据驱动改造③): 最终分数 =
// 线框颜色分布匹配 × (0.6 + 0.4×类别先验)。分布=CPU按种子先验²加权统计的
// HSV边缘直方图(用户线框上/内的实际颜色 — 风主令: 不能只靠预设颜色分布),
// 类别先验(硬编码色域知识)仅作正则防歧义(线框圈住多类时偏好该属性类)。
// ============================================================================
cbuffer CB : register(b0) {
    uint  gW;
    uint  gH;
    uint  gDir;
    uint  gUseHsv;
    float gTol2;
    float gHueW;
    float gSatW;
    float gValW;
    float gHsvSum;
    float gSigma2;
    uint  gSemantic; // 类别(ObjectKind); 0=直通(不跑本pass)
    float gSemThresh;
    uint  gSeedX;
    uint  gSeedY;
    uint  gCap;
    uint  gCount;
};

Texture2D<uint4>          gRgba  : register(t0); // R8G8B8A8_UINT
Texture2D<float>          gPrior : register(t1); // 先验分数(cs_semantic_prior)
StructuredBuffer<float>   gHist  : register(t2); // 64 float: [0..35]hue
                                                 // [36..51]val [52..59]sat
RWTexture2D<float>        gScore : register(u0); // 融合分数输出

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= gW || tid.y >= gH) return;
    int2 p = int2(tid.x, tid.y);
    float prior = gPrior[p];
    if (gSemantic == 0) { gScore[p] = prior; return; }

    float3 c = gRgba[p].xyz / 255.0;
    float mx = max(c.r, max(c.g, c.b));
    float mn = min(c.r, min(c.g, c.b));
    float d = mx - mn;
    float v = mx;
    float s = mx > 1e-4 ? d / mx : 0.0;
    float h = 0.0;
    if (d > 1e-6) {
        if (mx == c.r)      h = 60.0 * fmod((c.g - c.b) / d, 6.0);
        else if (mx == c.g) h = 60.0 * ((c.b - c.r) / d + 2.0);
        else                h = 60.0 * ((c.r - c.g) / d + 4.0);
        if (h < 0.0) h += 360.0;
    }
    uint bh = (uint)(h / 10.0) % 36;
    uint bv = min((uint)(v * 16.0), 15);
    uint bs = min((uint)(s * 8.0), 7);
    // hue=类别硬约束(峰值归一直方图); 亮/饱和仅软调制 — 真实照片光照
    // 渐变跨bin时仍留在分布支撑内(直方图CPU侧已5点宽核+0.12下限)
    // base=0.3让val/sat桶低支撑能真正压低score(天空/他类误匹配场景)
    float data;
    if (s < 0.12) {
        // 灰白像素hue不可信(阴天云/雾): 由亮度+饱和分布承载
        data = 0.5 * gHist[36 + bv] + 0.5 * gHist[52 + bs];
    } else {
        data = gHist[bh] * (0.3 + 0.35 * gHist[36 + bv] +
                            0.35 * gHist[52 + bs]);
    }

    // 幂融合→乘性软调制: score = data × (0.6 + 0.4×prior)。
    // 用户线框分布实质主导(秋草/换季非预设色 prior低仍可过), 类别知识
    // 仅作跨类歧义偏好(线框圈住多类时本类 0.6→1.0 增益压它类)
    float score = saturate(data) * (0.6 + 0.4 * saturate(prior));
    gScore[p] = score;
}
