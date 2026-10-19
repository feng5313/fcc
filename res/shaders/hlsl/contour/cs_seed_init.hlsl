// ============================================================================
// 自动匹配轮廓 — 种子初始化: N个线框采样点写入标签纹理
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
    uint  gSemantic;   // #2272 语义类别(0=魔术棒; 否则ObjectKind)
    float gSemThresh;  // #2272 语义分数阈值
    uint  gSeedX;
    uint  gSeedY;
    uint  gCap;
    uint  gCount;   // 种子数
};

StructuredBuffer<uint4> gSeedPos : register(t0); // xy=窗口局部像素坐标
Texture2D<float>        gScore  : register(t1);  // #2272 语义类别分数
RWTexture2D<uint>       gLabel   : register(u0);

[numthreads(64, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= gCount) return;
    uint4 s = gSeedPos[tid.x];
    // 语义模式: 离类种子(分数<阈值)不写标签 — 免单像素标签岛混入匹配环
    if (gSemantic != 0 && gScore[int2(s.x, s.y)] < gSemThresh) return;
    gLabel[int2(s.x, s.y)] = tid.x + 1;
}
