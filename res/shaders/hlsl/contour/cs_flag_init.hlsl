// ============================================================================
// 自动匹配轮廓 — 外侧泛洪种子初始化: 工作窗边界上的非U像素 → gFlag=1,
// 经 cs_flag_scan 沿 ~U(mask==0) 扫描线传播 = O(外侧可达区)。
// 内侧 I 无需单独泛洪: I = ~(U∪O) 即 ~U 中被 U 包围的封闭口袋
// (白背景围目标时窗口边界全为U → O=∅ → I=整个~U目标)。
// ============================================================================
cbuffer CB : register(b0) {
    uint  gW;
    uint  gH;
    uint  gDir;     // 保留(0)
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

Texture2D<uint>    gMask : register(t0); // U匹配联合mask(0/1)
RWTexture2D<uint>  gFlag : register(u0); // O泛洪标记(调用前已清零)

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= gW || tid.y >= gH) return;
    if (gMask[int2(tid.xy)] != 0) return;      // U内不可作为泛洪种子
    if (tid.x == 0 || tid.y == 0 || tid.x == gW - 1 || tid.y == gH - 1)
        gFlag[int2(tid.xy)] = 1;
}
