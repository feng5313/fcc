// ============================================================================
// 自动匹配轮廓 — 可分离高斯模糊(羽化): σ=r/2, 权重即时计算归一化。
// 0.5等值线保持原边界位置(羽化只平滑不位移), 与CPU旧实现同语义。
// gDir: 0=水平 1=垂直 (乒乓两纹理轮转)
// ============================================================================
cbuffer CB : register(b0) {
    uint  gW;
    uint  gH;
    uint  gDir;     // 0=水平 1=垂直
    uint  gUseHsv;  // 高位存半径: gUseHsv>>8 (低8位保留兼容布局)
    float gTol2;
    float gHueW;
    float gSatW;
    float gValW;
    float gHsvSum;
    float gSigma2;  // 2σ²
    float gPad2;
    float gPad3;
    uint  gSeedX;
    uint  gSeedY;
    uint  gCap;
    uint  gCount;
};

Texture2D<float>   gSrc : register(t0);
RWTexture2D<float> gDst : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= gW || tid.y >= gH) return;
    int r = (int)(gUseHsv >> 8);
    int cx = (int)tid.x, cy = (int)tid.y;
    float sum = 0.0, wsum = 0.0;
    if (gDir == 0) {
        for (int k = -r; k <= r; k++) {
            int x = clamp(cx + k, 0, (int)gW - 1);
            float w = exp(-(float)(k * k) / gSigma2);
            sum += gSrc[int2(x, cy)] * w;
            wsum += w;
        }
    } else {
        for (int k = -r; k <= r; k++) {
            int y = clamp(cy + k, 0, (int)gH - 1);
            float w = exp(-(float)(k * k) / gSigma2);
            sum += gSrc[int2(cx, y)] * w;
            wsum += w;
        }
    }
    gDst[int2(tid.xy)] = sum / max(wsum, 1e-9);
}
