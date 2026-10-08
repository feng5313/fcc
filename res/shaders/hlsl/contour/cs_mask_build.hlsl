// ============================================================================
// 自动匹配轮廓 — 二值U mask 构建:
//   gDir(srcMode) 0: gMask = (gLabel != 0)          直接由标签
//                 1: gMask = (gFloat > 0.5)         羽化模糊后阈值
// ============================================================================
cbuffer CB : register(b0) {
    uint  gW;
    uint  gH;
    uint  gDir;     // srcMode: 0=标签 1=羽化浮点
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
    uint  gCount;
};

Texture2D<uint>    gLabel : register(t0);
Texture2D<float>   gFloat : register(t1);
RWTexture2D<uint>  gMask  : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= gW || tid.y >= gH) return;
    if (gDir == 0)
        gMask[int2(tid.xy)] = gLabel[int2(tid.xy)] != 0 ? 1 : 0;
    else
        gMask[int2(tid.xy)] = gFloat[int2(tid.xy)] > 0.5 ? 1 : 0;
}
