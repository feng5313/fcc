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
    float gPad2;
    float gPad3;
    uint  gSeedX;
    uint  gSeedY;
    uint  gCap;
    uint  gCount;   // 种子数
};

StructuredBuffer<uint4> gSeedPos : register(t0); // xy=窗口局部像素坐标
RWTexture2D<uint>       gLabel   : register(u0);

[numthreads(64, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= gCount) return;
    uint4 s = gSeedPos[tid.x];
    gLabel[int2(s.x, s.y)] = tid.x + 1;
}
