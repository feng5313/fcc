// ============================================================================
// 自动匹配轮廓 — 标签→浮点mask (羽化前级): gOut = (gLabel!=0) ? 1 : 0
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
    uint  gCount;
};

Texture2D<uint>   gLabel : register(t0);
RWTexture2D<float> gOut  : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= gW || tid.y >= gH) return;
    gOut[int2(tid.xy)] = gLabel[int2(tid.xy)] != 0 ? 1.0 : 0.0;
}
