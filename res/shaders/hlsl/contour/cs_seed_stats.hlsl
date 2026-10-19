// ============================================================================
// 自动匹配轮廓 — 种子统计采集 (#2272 数据驱动改造②): 每种子从先验分数纹理
// 采样该种子位置的类别先验分, 与种子HSV一起写入统计缓冲 → CPU回读后按
// 先验权重(0.25+0.75×prior, 抗离类种子污染)累积HSV边缘直方图。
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
    uint  gSemantic;
    float gSemThresh;
    uint  gSeedX;
    uint  gSeedY;
    uint  gCap;
    uint  gCount;   // 种子数
};

StructuredBuffer<uint4> gSeedPos  : register(t0);   // xy=窗口局部像素坐标
Texture2D<float>        gScore    : register(t1);   // 先验分数(窗口局部)
Texture2D<uint4>        gRgba     : register(t2);   // R8G8B8A8_UINT(窗口局部)
RWStructuredBuffer<float4> gStats : register(u0);   // [i] = (prior, h, s, v)

[numthreads(64, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= gCount) return;
    uint4 s = gSeedPos[tid.x];
    float prior = gScore[int2(s.x, s.y)];
    float4 c = gRgba[int2(s.x, s.y)] / 255.0;
    float mx = max(c.x, max(c.y, c.z));
    float mn = min(c.x, min(c.y, c.z));
    float d = mx - mn;
    float v = mx;
    float sat = mx > 1e-4 ? d / mx : 0.0;
    float h = 0.0;
    if (d > 1e-6) {
        if (mx == c.x)      h = 60.0 * fmod((c.y - c.z) / d, 6.0);
        else if (mx == c.y) h = 60.0 * ((c.z - c.x) / d + 2.0);
        else                h = 60.0 * ((c.x - c.y) / d + 4.0);
        if (h < 0.0) h += 360.0;
    }
    gStats[tid.x] = float4(prior, h, sat, v);
}
