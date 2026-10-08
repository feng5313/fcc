// ============================================================================
// 自动匹配轮廓 — 环边界像素提取(append):
//   U(mask≠0) 且 4邻域触及目标区域:
//     外扩(mode=1): 目标=O(窗口边界经~U可达); U触及工作窗边也算边界
//                   (泄漏语义由CPU端重试/拒绝裁定)
//     收缩(mode=0): 目标=I = ~(U∪O) 即 ~U 被 U 包围的封闭口袋
//                   (邻域 mask==0 且 flag==0)
//   输出: gOut[i] = (x<<16)|y (原子的独占索引), gCounter[0]=总数,
//         gCounter[1]=泄漏标志(U触及工作窗边)
// ============================================================================
cbuffer CB : register(b0) {
    uint  gW;
    uint  gH;
    uint  gDir;     // mode: 1=外扩(O) 0=收缩(I)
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
    uint  gCap;     // gOut容量(超出丢弃, 计数仍准)
    uint  gCount;
};

Texture2D<uint>        gMask    : register(t0);
Texture2D<uint>        gFlag    : register(t1);
RWStructuredBuffer<uint> gOut    : register(u0);
RWStructuredBuffer<uint> gCounter : register(u1);

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= gW || tid.y >= gH) return;
    if (gMask[int2(tid.xy)] == 0) return;
    uint x = tid.x, y = tid.y;
    bool onBorder = x == 0 || y == 0 || x == gW - 1 || y == gH - 1;
    if (onBorder)
        InterlockedOr(gCounter[1], 1); // 泄漏: U抵达工作窗边(CPU重试/拒绝)
    bool touch = (x > 0 && gFlag[int2(x - 1, y)] != 0) ||
                 (x < gW - 1 && gFlag[int2(x + 1, y)] != 0) ||
                 (y > 0 && gFlag[int2(x, y - 1)] != 0) ||
                 (y < gH - 1 && gFlag[int2(x, y + 1)] != 0);
    if (gDir == 0) { // 收缩: 邻接 I = 口袋(mask==0 且 flag==0)
        touch = (x > 0 && gMask[int2(x - 1, y)] == 0 &&
                 gFlag[int2(x - 1, y)] == 0) ||
                (x < gW - 1 && gMask[int2(x + 1, y)] == 0 &&
                 gFlag[int2(x + 1, y)] == 0) ||
                (y > 0 && gMask[int2(x, y - 1)] == 0 &&
                 gFlag[int2(x, y - 1)] == 0) ||
                (y < gH - 1 && gMask[int2(x, y + 1)] == 0 &&
                 gFlag[int2(x, y + 1)] == 0);
    }
    if (gDir == 1 && onBorder)
        touch = true; // 外扩: 工作窗边=泛洪区延续(终轮全图时=图像边缘)
    if (!touch) return;
    uint idx;
    InterlockedAdd(gCounter[0], 1, idx);
    if (idx < gCap)
        gOut[idx] = (x << 16) | y;
}
