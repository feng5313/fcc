// ============================================================================
// 自动匹配轮廓 — 泛洪/掩码初始化:
//   dir=0 (外扩O): 工作窗边界上的非U像素 → gFlag=1, 经 cs_flag_scan
//     沿 ~U(mask==0) 传播 = 外侧可达区
//   dir=1 (收缩I): gFlag = 线框多边形内部掩码(pointInPoly, 含U像素);
//     不需传播 — cs_edge_extract 直接取 M=U∩线框内部 的边界,
//     结果恒⊆原线框 (泛洪法会越过线框漏到外侧 → 两模式同结果#10785)
// ============================================================================
cbuffer CB : register(b0) {
    uint  gW;
    uint  gH;
    uint  gDir;     // 0=O边界种子 1=I线框内部掩码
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
    uint  gCount;   // dir=1: 线框锚点数
};

Texture2D<uint>    gMask : register(t0); // U匹配联合mask(0/1)
StructuredBuffer<float4> gPoly : register(t1); // 线框锚点环(窗口局部像素xy)
RWTexture2D<uint>  gFlag : register(u0); // 泛洪标记(调用前已清零)

// 射线法点在多边形内(与CPU pointInPoly同源)
bool pointInPoly(uint x, uint y) {
    bool inside = false;
    int n = (int)gCount;
    for (int i = 0, j = n - 1; i < n; j = i++) {
        float2 a = gPoly[i].xy;
        float2 b = gPoly[j].xy;
        if ((a.y > (float)y) != (b.y > (float)y)) {
            float t = ((float)y - a.y) / (b.y - a.y);
            if ((float)x < a.x + t * (b.x - a.x))
                inside = !inside;
        }
    }
    return inside;
}

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= gW || tid.y >= gH) return;
    if (gDir == 0) {
        if (gMask[int2(tid.xy)] != 0) return; // U内不可作为泛洪种子
        if (tid.x == 0 || tid.y == 0 || tid.x == gW - 1 || tid.y == gH - 1)
            gFlag[int2(tid.xy)] = 1;
    } else {
        // 收缩: 内部掩码(含U像素, 供边界提取用, 不参与泛洪)
        if (pointInPoly(tid.x, tid.y))
            gFlag[int2(tid.xy)] = 1;
    }
}
