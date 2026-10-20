// ============================================================================
// 自动匹配轮廓 — N点并发魔术棒: 扫描线标签传播
// 标签语义: gLabel[x,y] = 种子id+1 (0=未匹配)。种子各自持有参考色
// (YCbCr+可选HSV), 像素采纳邻居标签前须通过该标签的容差颜色判定 —
// 标签单调只增, 单标签传播保持"同色链连通回种子"不变式,
// 全部种子区域并集 = 经典魔术棒容差flood fill并集(多点并发)。
// 4方向扫描线轮转(L→R/R→L/T→B/B→T): 每线程独占一行/列,
// 单纹理读写在同线程内串行 = 无跨线程读写冲突(免ping-pong);
// 一次扫描沿方向无限传播, 轮转次数≈区域边界方向交替数(典型<32)。
// ============================================================================
cbuffer CB : register(b0) {
    uint  gW;
    uint  gH;
    uint  gDir;     // 0=L→R 1=R→L 2=T→B 3=B→T
    uint  gUseHsv;  // HSV多维判据启用
    float gTol2;    // 容差²(YCbCr量纲)
    float gHueW;
    float gSatW;
    float gValW;
    float gHsvSum;
    float gSigma2;
    uint  gSemantic;   // #2272 语义类别(0=魔术棒YCbCr; 否则ObjectKind)
    float gSemThresh;  // #2272 语义分数判定阈值
    uint  gSeedX;
    uint  gSeedY;
    uint  gCap;
    uint  gCount;
};

Texture2D<uint4>       gRgba  : register(t0); // R8G8B8A8_UINT
StructuredBuffer<float4> gSeedCol : register(t1); // [2i]=YCbCr [2i+1]=HSV
Texture2D<float>       gScore : register(t2);  // #2272 语义类别分数(R32_FLOAT)
StructuredBuffer<uint4> gSeedPos : register(t3); // #2272 种子窗口局部xy(生长限距用)
RWTexture2D<uint>      gLabel : register(u0);
RWStructuredBuffer<uint> gCounter : register(u1); // [0]=本轮变化像素数

// 与 CPU 端 yccDist2 同源: YCbCr(色度0.25²权重) + HSV多维加权惩罚
// #2272 语义模式: 判据=语义分数≥阈值×生长系数(gSeedY=模式: 扩展模式
// ×0.70: 天空富余0.4+活/山坡雾碎片0.2-0.28死#10694, 收缩模式×0.90紧贴)。
// 生长限距仅物体类(人脸): 区域类(天空/水面/树林/草地)小种子必须能
// 扩展到完整区域
bool matchSeed(uint x, uint y, uint lab) {
    if (gSemantic != 0) {
        float growK = gSeedY == 1u ? 0.70 : 0.90;
        if (gScore[int2(x, y)] < gSemThresh * growK)
            return false;
        if (gSeedX > 0 && gSemantic == 6) {
            uint4 sp = gSeedPos[lab - 1];
            int2 d = int2((int)x - (int)sp.x, (int)y - (int)sp.y);
            if (dot(d, d) > (float)gSeedX * (float)gSeedX)
                return false;
        }
        return true;
    }
    uint4 c = gRgba[int2(x, y)];
    float r = (float)c.x, g = (float)c.y, b = (float)c.z;
    float4 sycc = gSeedCol[2 * (lab - 1)];
    float dy = (0.299 * r + 0.587 * g + 0.114 * b) - sycc.x;
    float dcb = (-0.169 * r - 0.331 * g + 0.5 * b) - sycc.y;
    float dcr = (0.5 * r - 0.419 * g - 0.081 * b) - sycc.z;
    float d2 = dy * dy + (dcb * dcb + dcr * dcr) * 0.0625;
    if (gUseHsv) {
        float4 shsv = gSeedCol[2 * (lab - 1) + 1];
        float mx = max(r, max(g, b)), mn = min(r, min(g, b));
        float d = mx - mn;
        float s = mx > 0.0 ? d / mx : 0.0;
        float h = 0.0;
        if (d > 1e-6) {
            if (mx == r)      h = 60.0 * fmod((g - b) / d, 6.0);
            else if (mx == g) h = 60.0 * ((b - r) / d + 2.0);
            else              h = 60.0 * ((r - g) / d + 4.0);
            if (h < 0.0) h += 360.0;
        }
        float dh = abs(h - shsv.x);
        if (dh > 180.0) dh = 360.0 - dh; // 色相环圆形距离
        dh *= (1.0 / 180.0);
        float ds = s - shsv.y;
        float dv = (mx - shsv.z) * (1.0 / 255.0);
        float hsv2 = (gHueW * dh * dh + gSatW * ds * ds + gValW * dv * dv) / gHsvSum;
        d2 += hsv2 * (65025.0 / 3.0);
    }
    return d2 <= gTol2;
}

[numthreads(64, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    bool changed = false;
    uint ln = tid.x; // 注意: line是HLSL保留字
    if (gDir <= 1) { // 水平扫描: 1线程/行
        if (ln < gH) {
            uint carry = 0;
            if (gDir == 0) {
                for (uint x = 0; x < gW; x++) {
                    uint cur = gLabel[int2(x, ln)];
                    if (cur == 0 && carry != 0 && matchSeed(x, ln, carry)) {
                        gLabel[int2(x, ln)] = carry;
                        cur = carry;
                        changed = true;
                    }
                    carry = cur;
                }
            } else {
                for (int xx = (int)gW - 1; xx >= 0; xx--) {
                    uint x = (uint)xx;
                    uint cur = gLabel[int2(x, ln)];
                    if (cur == 0 && carry != 0 && matchSeed(x, ln, carry)) {
                        gLabel[int2(x, ln)] = carry;
                        cur = carry;
                        changed = true;
                    }
                    carry = cur;
                }
            }
        }
    } else { // 垂直扫描: 1线程/列
        if (ln < gW) {
            uint carry = 0;
            if (gDir == 2) {
                for (uint y = 0; y < gH; y++) {
                    uint cur = gLabel[int2(ln, y)];
                    if (cur == 0 && carry != 0 && matchSeed(ln, y, carry)) {
                        gLabel[int2(ln, y)] = carry;
                        cur = carry;
                        changed = true;
                    }
                    carry = cur;
                }
            } else {
                for (int yy = (int)gH - 1; yy >= 0; yy--) {
                    uint y = (uint)yy;
                    uint cur = gLabel[int2(ln, y)];
                    if (cur == 0 && carry != 0 && matchSeed(ln, y, carry)) {
                        gLabel[int2(ln, y)] = carry;
                        cur = carry;
                        changed = true;
                    }
                    carry = cur;
                }
            }
        }
    }
    if (changed) InterlockedAdd(gCounter[0], 1);
}
