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
    // gHueW槽在此pass复用为valFloor(种子亮度5%分位-0.25)
    float data;
    float grayData = 0.5 * gHist[36 + bv] + 0.5 * gHist[52 + bs];
    float wC = smoothstep(0.10, 0.45, s);
    if (s < 0.10) {
        // 灰白像素hue不可信(阴天云/雾): 由亮度+饱和分布承载
        data = grayData;
    } else {
        float colorData = gHist[bh] * (0.3 + 0.35 * gHist[36 + bv] +
                                       0.35 * gHist[52 + bs]);
        // 低饱和淡彩像素(白云偏蓝/雾偏黄)hue实为通道噪声所致不可信:
        // 饱和度软混合(s=0.10纯灰白→s=0.45纯彩色), hue桶错位不硬断链
        data = lerp(grayData, colorData, wC);
    }
    // val门仅彩色路径(同hue暗异类如岩石被压); 灰白暗云是天空合法形态
    // (prior高0.6+), 灰白暗异类(岩石灰纹理prior≈0)由prior调制压制
    data *= lerp(1.0, smoothstep(gHueW, gHueW + 0.20, v), wC);

    // 幂融合→乘性软调制: score = data × priorMod。
    // 灰白路径调制宽(0.15+0.85p): 亮云(prior0.9+)过/谷底平原亮雾(prior
    // 0.03-0.2位置压)死 — hue不可信像素靠先验+位置区分; 彩色路径窄
    // (0.6+0.4p): 数据直方图主导(秋草等非预设色 prior低仍可过)
    float priorMod = lerp(0.15 + 0.85 * saturate(prior),
                          0.6 + 0.4 * saturate(prior), wC);
    float score = saturate(data) * priorMod;
    gScore[p] = score;
}
