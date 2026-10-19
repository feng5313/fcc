// ============================================================================
// 自动匹配轮廓 — 语义补充种子收割 pass (#2272 #10694): 水面/天空等目标区
// 常被桥墩/山脊/云隙分隔成多个连通块, 单区域flood只覆盖种子所在块。
// 8×5网格统计每格"未匹配且分数≥生长阈值"占比, >25%的格输出格中心为
// 补充种子(含该格内最高分像素坐标) — 供主pass并入种子缓冲重跑wand,
// 自动收割所有同类分隔块。纯GPU, 1 dispatch+小回读。
// ============================================================================
cbuffer CB : register(b0) {
    uint  gW;
    uint  gH;
    uint  gGX;     // 网格X数(8)
    uint  gGY;     // 网格Y数(5)
    float gThresh; // 生长阈值(semThresh×growK)
    float gPad1;
    float gPad2;
    float gPad3;
    uint  gPad4;
    uint  gPad5;
    uint  gPad6;
    uint  gPad7;
    uint  gPad8;
    uint  gPad9;
    uint  gPad10;
    uint  gPad11;
};

Texture2D<float>   gScore : register(t0);  // 语义分数
Texture2D<uint>    gLabel : register(t1);  // wand标签(0=未匹配)
Texture2D<float>   gPrior : register(t2);  // 类先验(格先验均值过滤用)

// [i]=x=格中心x y=格中心y z=最高分px(x高16|y低16) w=占比
RWStructuredBuffer<uint4> gOut : register(u0);
RWStructuredBuffer<uint>  gCnt : register(u1); // [0]=收割数

[numthreads(1, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint cell = tid.x; // 40格
    uint gx = cell % gGX, gy = cell / gGX;
    if (gx >= gGX || gy >= gGY) return;
    int x0 = (int)(gx * gW / gGX), x1 = (int)((gx + 1) * gW / gGX);
    int y0 = (int)(gy * gH / gGY), y1 = (int)((gy + 1) * gH / gGY);
    int n = 0, hit = 0;
    int bx = 0, by = 0;
    float bs = -1.0;
    for (int y = y0; y < y1; y += 8) {
        for (int x = x0; x < x1; x += 8) {
            float sc = gScore[int2(x, y)];
            if (gLabel[int2(x, y)] == 0 && sc >= gThresh) {
                hit++;
                if (sc > bs) { bs = sc; bx = x; by = y; }
            }
            n++;
        }
    }
    if (n <= 0) return;
    float ratio = (float)hit / (float)n;
    if (ratio < 0.25 || bs < 0.0) return;
    // 格先验均值过滤: 该格平均先验太低(非本类区)不收割
    float psum = 0.0;
    int pn = 0;
    for (int py = y0; py < y1; py += 16) {
        for (int px = x0; px < x1; px += 16) {
            psum += gPrior[int2(px, py)];
            pn++;
        }
    }
    if (pn > 0 && psum / (float)pn < 0.10) return;

    uint4 o;
    o.x = (uint)((x0 + x1) / 2);
    o.y = (uint)((y0 + y1) / 2);
    o.z = ((uint)bx << 16) | (uint)by;
    o.w = asuint(ratio);
    uint idx;
    InterlockedAdd(gCnt[0], 1, idx);
    if (idx < 64) gOut[idx] = o;
}
