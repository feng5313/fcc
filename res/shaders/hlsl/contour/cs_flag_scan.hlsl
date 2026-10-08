// ============================================================================
// 自动匹配轮廓 — 二值泛洪扫描线传播: gFlag 沿 ~U(mask==0) 4方向轮转扩散
// 与 cs_wand_scan 同骨架(单纹理免ping-pong); 判定仅 mask==0, 无颜色比较。
// [branch]属性: 含UAV写入的分支禁止编译器展平(否则D3DCompile
// "internal error: flattened side effect")。
// ============================================================================
cbuffer CB : register(b0) {
    uint  gW;
    uint  gH;
    uint  gDir;     // 0=L→R 1=R→L 2=T→B 3=B→T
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

Texture2D<uint>        gMask    : register(t0);
RWTexture2D<uint>      gFlag    : register(u0);
RWStructuredBuffer<uint> gCounter : register(u1); // [0]=本轮变化像素数

[numthreads(64, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    bool changed = false;
    uint ln = tid.x; // 注意: line是HLSL保留字
    [branch]
    if (gDir == 0) { // L→R: 1线程/行
        if (ln >= gH) return;
        uint carry = 0;
        for (uint x = 0; x < gW; x++) {
            if (gMask[int2(x, ln)] != 0) { carry = 0; continue; } // U阻断
            if (gFlag[int2(x, ln)] == 0 && carry != 0) {
                gFlag[int2(x, ln)] = 1;
                changed = true;
            }
            carry = gFlag[int2(x, ln)];
        }
    }
    [branch]
    if (gDir == 1) { // R→L
        if (ln >= gH) return;
        uint carry = 0;
        for (int xx1 = (int)gW - 1; xx1 >= 0; xx1--) {
            uint x = (uint)xx1;
            if (gMask[int2(x, ln)] != 0) { carry = 0; continue; }
            if (gFlag[int2(x, ln)] == 0 && carry != 0) {
                gFlag[int2(x, ln)] = 1;
                changed = true;
            }
            carry = gFlag[int2(x, ln)];
        }
    }
    [branch]
    if (gDir == 2) { // T→B: 1线程/列
        if (ln >= gW) return;
        uint carry = 0;
        for (uint y = 0; y < gH; y++) {
            if (gMask[int2(ln, y)] != 0) { carry = 0; continue; }
            if (gFlag[int2(ln, y)] == 0 && carry != 0) {
                gFlag[int2(ln, y)] = 1;
                changed = true;
            }
            carry = gFlag[int2(ln, y)];
        }
    }
    [branch]
    if (gDir == 3) { // B→T
        if (ln >= gW) return;
        uint carry = 0;
        for (int yy1 = (int)gH - 1; yy1 >= 0; yy1--) {
            uint y = (uint)yy1;
            if (gMask[int2(ln, y)] != 0) { carry = 0; continue; }
            if (gFlag[int2(ln, y)] == 0 && carry != 0) {
                gFlag[int2(ln, y)] = 1;
                changed = true;
            }
            carry = gFlag[int2(ln, y)];
        }
    }
    if (changed) InterlockedAdd(gCounter[0], 1);
}
