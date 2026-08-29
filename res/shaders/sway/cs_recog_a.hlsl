// ============================================================================
// cs_recog_a.hlsl — #1694 v10 GPU识别 管线A (特征/种子/JFA分割/聚合/行跨度)
//  (管线B: cs_recog_b.hlsl — 分型+树干曲线+树冠封闭曲线+草叶/柳枝链)
//  SM5 CS 最多 8 UAV → 两文件分开编, UAV 寄存器各自独立分配.
//
// 风主指令链: #8053(分树种/草种) → #8086(物理数据=曲线,匹配像素轮廓)
//           → 最新: 完全重写, 用 GPU Compute Shader 识别
// ============================================================================
#define WORK    1024
#define MSSCL   4            // WORK/MRES
#define MAXCAND 32768
#define MAXSEED 1024
#define CELLN   128          // 格元网格边长 (WORK/CELLSZ; CELLSZ=8)

cbuffer CB : register(b0) {
    float4 r0;   // x=imgW y=imgH z=maskMres w=0
    float4 r1;   // x=slot(0=F/1=G) y=gHi z=gLo w=maskMeanL
    float4 r2;   // x=lumHi y=lumLo z=minCells w=cellSize
    float4 r3;   // x=candCount y=seedCount z=fillCount w=jfaStep
    float4 r4;   // x=chainMinRows y=chainStep z=contourMaxSide w=trunkStep
    float4 r5;   // x=willowMaxHalfW(work px) y=fillValue z=0 w=0
};
#define IMGW     r0.x
#define IMGH     r0.y
#define MRES     r0.z
#define SLOT     r1.x
#define GHI      r1.y
#define GLO      r1.z
#define LUMHI    r2.x
#define LUMLO    r2.y
#define MINCELLS r2.z
#define CELLSZ   r2.w
#define CANDN    r3.x
#define SEEDN    r3.y
#define FILLCNT  r3.z
#define JSTEP    r3.w
#define FILLVAL  r5.y
#define FILLOFF  r5.z
#define AMPQ     r5.w   // 纹理幅值门限 (量化后: ampQ=amp/2, 0..63)

// ── SRV ────────────────────────────────────────────────────────────────
Texture2D<float4> imageTex   : register(t0);   // WORK² RGBA 下采样原图
Texture2D<float>  forestMask : register(t1);   // MRES² R8
Texture2D<float>  grassMask  : register(t2);
Texture2D<uint>   featTex    : register(t3);   // 打包: lum|grn+128<<8|yel+128<<16|bits<<24
Texture2D<uint>   labelIn    : register(t4);   // JFA 读

// ── UAV (8个: u0..u7) ──────────────────────────────────────────────────
RWTexture2D<uint>        uFeat   : register(u0);
RWStructuredBuffer<uint> uMisc   : register(u1);
// uMisc: [0]sumL_F [1]cnt_F [2]sumL_G [3]cnt_G [4]ptCnt [5]hdrCnt
//        [6]candCnt [7]seedCnt [8..15]备用
RWStructuredBuffer<uint4> uCand  : register(u2);   // 候选[0..MAXCAND) 种子[MAXCAND..)
RWStructuredBuffer<uint> uCell   : register(u3);   // CELLN² 格元冠军
RWTexture2D<uint>        uLabel  : register(u4);
RWStructuredBuffer<uint> uStatsE : register(u5);   // 2048×10 per-seed统计
RWStructuredBuffer<uint> uSpMin  : register(u6);   // 2048×WORK 行最小x
RWStructuredBuffer<uint> uSpMax  : register(u7);   // 2048×WORK 行最大x+1

// ── 工具 (特征打包: R=lum G=green+128 B=yell+128 A=slotbits+ampQ<<2 → u32)
//   ampQ = 局部绿优势纹理幅值/2 (5×5 步长2 max-min): 树冠/草=斑点纹理(高),
//   水面倒影/天空雾霭=平滑渐变(低) → 植被可信度纹理判据 (#1694 fb审计:
//   湖面绿褐水色度与树冠不可分, 唯纹理可辨)
float featLum(uint p)   { return (float)(p & 255u); }
float featGreen(uint p) { return (float)((p >> 8) & 255u) - 128.0; }
float featYell(uint p)  { return (float)((p >> 16) & 255u) - 128.0; }
uint  featBits(uint p)  { return (p >> 24) & 255u; }
uint  featAmpQ(uint p)  { return (featBits(p) >> 2) & 63u; }
// slotBit = 槽掩码 AND 纹理可信 (全下游: 种子/聚合/span/游程链 统一语义)
//   纹理阈亮度自适应 (#1694 二轮): 暗森林 green 绝对变化小, 固定阈值会把
//   阴影针叶林误杀 (黑洞) → ampThrQ = max(AMPQ, lum*0.07): 暗区(40)→5,
//   中亮(83)→6, 亮草(150)→11, 云雪(240)→17 (亮区要求更强斑驳纹理)
bool  slotBit(uint p) {
    if ((featBits(p) & (SLOT < 0.5 ? 1u : 2u)) == 0u) return false;
    float thr = max(AMPQ, featLum(p) * 0.05);
    return featAmpQ(p) >= (uint)clamp(thr, 0.0, 63.0);
}
uint  slotBase()        { return SLOT < 0.5 ? 0u : 1024u; }

// ============================================================================
// csFeatures: 原图(已下采样 WORK²) + 双 mask → 特征纹理 (uint32 打包)
//   含 5×5(步长2) 绿优势纹理幅值 amp (水面/天空平滑 vs 树冠/草斑驳)
// ============================================================================
float recogGreenAt(int2 p) {
    p = clamp(p, int2(0, 0), int2(WORK - 1, WORK - 1));
    float4 px = imageTex.Load(int3(p, 0)) * 255.0;
    return px.g - 0.5f * (px.r + px.b);
}

[numthreads(8, 8, 1)]
void csFeatures(uint3 id : SV_DispatchThreadID) {
    if (id.x >= WORK || id.y >= WORK) return;
    float4 px = imageTex.Load(int3(id.xy, 0)) * 255.0;      // RGBA 0..255
    float mf = forestMask.Load(int3(id.xy / MSSCL, 0));
    float mg = grassMask.Load(int3(id.xy / MSSCL, 0));
    uint bits = (mf > 0.5 ? 1u : 0u) | (mg > 0.5 ? 2u : 0u);
    float lum   = 0.299f * px.r + 0.587f * px.g + 0.114f * px.b;
    float green = clamp(px.g - 0.5f * (px.r + px.b), -128.0, 127.0);  // 绿优势
    float yell  = clamp(px.r - px.b, -128.0, 127.0);                  // 黄度(柳判别)
    // 青绿色相拒绝 (#1694 三轮: 绿松石浅水 hue>150° 与植被重叠):
    //   b>r 且 2b>r+g (hue>150° 等价式) → 非植被, 槽位清零
    if (px.b > px.r && 2.0f * px.b > px.r + px.g) bits = 0u;
    // 纹理幅值: 5×5 步长2 采样 green max-min (9次Load, 水面平滑<8 树冠>12)
    float gmn = 1e9, gmx = -1e9;
    [unroll] for (int dy = -2; dy <= 2; dy += 2)
        [unroll] for (int dx = -2; dx <= 2; dx += 2) {
            float gv = recogGreenAt(id.xy + int2(dx, dy));
            gmn = min(gmn, gv); gmx = max(gmx, gv);
        }
    float amp = clamp(gmx - gmn, 0.0, 126.0);
    uint ampQ = (uint)round(amp * 0.5);                     // 量化 ÷2 → 0..63
    bits |= ampQ << 2;
    uint packv = (uint)clamp(lum, 0.0, 255.0)
               | ((uint)round(green + 128.0) << 8)
               | ((uint)round(yell + 128.0) << 16)
               | (bits << 24);
    uFeat[id.xy] = packv;
}

// ============================================================================
// csSlotStats: mask 内亮度总和/计数 → CPU 算均值 (受光判据基准)
// ============================================================================
[numthreads(8, 8, 1)]
void csSlotStats(uint3 id : SV_DispatchThreadID) {
    if (id.x >= WORK || id.y >= WORK) return;
    uint p = featTex.Load(int3(id.xy, 0));
    if (!slotBit(p)) return;
    uint b = SLOT < 0.5 ? 0u : 2u;
    InterlockedAdd(uMisc[b + 0], (uint)featLum(p));
    InterlockedAdd(uMisc[b + 1], 1u);
}

// ============================================================================
// csSeeds: 受光植被 (绿优势+高于均值亮度) 5×5 局部极大 → 候选 + 格元冠军
//   (#1694 风主"一棵一棵": 去掉 LUMHI 亮度门 — 暗色远林/密林暗株 无受光中
//   心 → 整片无实体; 绿门 GHI + slotBit(格掩码∧纹理) 已足够拒水面/岩石.
//   sc 仍含亮度项 → 亮心优先, 暗区在 24px NMS 外自成长株中心)
[numthreads(8, 8, 1)]
void csSeeds(uint3 id : SV_DispatchThreadID) {
    if (id.x >= WORK || id.y >= WORK) return;
    uint p = featTex.Load(int3(id.xy, 0));
    if (!slotBit(p)) return;
    float g = featGreen(p), l = featLum(p);
    if (g < GHI) return;
    float sc = g + 0.25f * l;
    // 完整 5×5 邻域抑制 (步长1, 25邻居): 含 ±1 邻居 → 同格等分候选互见,
    //   字典序唯一胜者, 消除 idx 原子竞争的非确定性
    [loop] for (int dy = -2; dy <= 2; dy++)
        [loop] for (int dx = -2; dx <= 2; dx++) {
            if (!dx && !dy) continue;
            int2 q = int2(id.xy) + int2(dx, dy);
            if (any(q < 0) || any(q >= WORK)) continue;
            uint pn = featTex.Load(int3(q, 0));
            if (!slotBit(pn)) continue;
            float gn = featGreen(pn);
            if (gn < GHI) continue;
            float scn = gn + 0.25f * featLum(pn);
            if (scn > sc || (scn == sc &&
                (q.y < (int)id.y || (q.y == (int)id.y && q.x < (int)id.x))))
                return;                                     // 被更强邻域抑制
        }
    uint idx;
    InterlockedAdd(uMisc[6], 1u, idx);
    if (idx >= MAXCAND) { InterlockedAdd(uMisc[6], -1u); return; }
    uCand[idx] = uint4(id.x, id.y, (uint)sc, 0u);
    // 格元冠军打包: sc*2^20 + 坐标键 y*1024+x (原子最大 = sc 最大, 平局坐标大者
    //   胜 — 与候选 idx 原子分配顺序无关 → 确定; sc<4096, xy<2^20)
    // 格元 8px/格 (CELLN=128): 树粒度 (#1694 风主"一棵一棵": 16px格+3×3格NMS
    //   =48px 抑制半径把相邻树并成巨实体 — 旧版沿岸整排树 1 巨圈)
    uint2 cell = min(id.xy / (uint)CELLSZ, uint2(CELLN - 1u, CELLN - 1u));
    InterlockedMax(uCell[cell.y * CELLN + cell.x],
                   (uint)sc * 1048576u + id.y * 1024u + id.x);
}

// ============================================================================
// csSeedCompact: 格冠军经 3×3 格邻域非最大抑制进入种子表
//   (种子=受光中心 ≈ 株数; uCand 尾段 MAXCAND..2*MAXCAND)
// ============================================================================
[numthreads(64, 1, 1)]
void csSeedCompact(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    if (i >= CANDN || i >= MAXCAND) return;
    uint4 c = uCand.Load(i);
    uint2 cell = min(c.xy / (uint)CELLSZ, uint2(CELLN - 1u, CELLN - 1u));
    uint v = uCell.Load(cell.y * CELLN + cell.x);
    if ((v & 1048575u) != (c.y * 1024u + c.x)) return;      // 非格冠军
    uint sc = c.z;
    [loop] for (int dy = -1; dy <= 1; dy++)                 // 3×3 格 NMS
        [loop] for (int dx = -1; dx <= 1; dx++) {           // (24px@工作分辨率;
            int2 q = (int2)cell + int2(dx, dy);             //  旧 48px 巨实体根因)
            if (any(q < 0) || any(q >= CELLN)) continue;
            if ((uCell.Load((uint)q.y * CELLN + (uint)q.x) >> 20) > sc) return;
        }
    uint si;
    InterlockedAdd(uMisc[7], 1u, si);
    if (si >= MAXSEED) { InterlockedAdd(uMisc[7], -1u); return; }
    uCand[MAXCAND + si] = uint4(c.xy, c.z, 0u);
}

// csSeedLabel: 种子像素写标签纹理 (JFA 源)
[numthreads(64, 1, 1)]
void csSeedLabel(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    if (i >= SEEDN || i >= MAXSEED) return;
    uint4 c = uCand.Load(MAXCAND + i);
    uLabel[min(c.xy, uint2(WORK - 1u, WORK - 1u))] = i + 1u;
}

// ============================================================================
// csJFA: 跳步泛洪一遍 (step=JSTEP) — 最近种子归属 (Voronoi 等距=单株界,
//   等价 CPU v9.1 桶优先队列分水岭的等距边界语义, 且完全数据并行)
// ============================================================================
[numthreads(8, 8, 1)]
void csJFA(uint3 id : SV_DispatchThreadID) {
    if (id.x >= WORK || id.y >= WORK) return;
    uint2 p = id.xy;
    uint best = labelIn.Load(int3(p, 0));
    float bd = 1e9;
    if (best) {
        int2 d = int2(p) - int2(uCand.Load(MAXCAND + best - 1u).xy);
        bd = (float)dot(d, d);
    }
    [loop] for (int dy = -1; dy <= 1; dy++)
        [loop] for (int dx = -1; dx <= 1; dx++) {
            if (!dx && !dy) continue;
            int2 q = int2(p) + int2(dx, dy) * (int)JSTEP;
            if (any(q < 0) || any(q >= WORK)) continue;
            uint l = labelIn.Load(int3(q, 0));
            if (!l) continue;
            int2 d = int2(p) - int2(uCand.Load(MAXCAND + l - 1u).xy);
            float dist = (float)dot(d, d);
            if (dist < bd) { bd = dist; best = l; }
            else if (dist == bd && best) {
                // 等距 tie-break: 种子坐标字典序 (与编号无关 → 确定)
                uint2 ca = uCand.Load(MAXCAND + l - 1u).xy;
                uint2 cb = uCand.Load(MAXCAND + best - 1u).xy;
                if (ca.y < cb.y || (ca.y == cb.y && ca.x < cb.x)) best = l;
            }
        }
    uLabel[p] = best;
}

// ============================================================================
// csAggregate: per-seed 统计 (仅 slot mask 内)
//  [0]面积 [1]sumX [2]sumY [3]minX [4]maxX+1 [5]minY [6]maxY+1
//  [7]sumL [8]sumYell+128 [9]sumGreen+128
// ============================================================================
[numthreads(8, 8, 1)]
void csAggregate(uint3 id : SV_DispatchThreadID) {
    if (id.x >= WORK || id.y >= WORK) return;
    uint p = featTex.Load(int3(id.xy, 0));
    if (!slotBit(p)) return;
    uint l = labelIn.Load(int3(id.xy, 0));
    if (!l) return;
    uint b = (slotBase() + (l - 1u)) * 10u;     // 每 seed 10 个字段
    InterlockedAdd(uStatsE[b + 0], 1u);
    InterlockedAdd(uStatsE[b + 1], id.x);
    InterlockedAdd(uStatsE[b + 2], id.y);
    InterlockedMin(uStatsE[b + 3], id.x);
    InterlockedMax(uStatsE[b + 4], id.x + 1u);
    InterlockedMin(uStatsE[b + 5], id.y);
    InterlockedMax(uStatsE[b + 6], id.y + 1u);
    InterlockedAdd(uStatsE[b + 7], (uint)featLum(p));
    InterlockedAdd(uStatsE[b + 8], (uint)(featYell(p) + 128.0));
    InterlockedAdd(uStatsE[b + 9], (uint)(featGreen(p) + 128.0));
}

// ============================================================================
// csRowSpans: per-seed 每行 [minX, maxX)
// ============================================================================
[numthreads(8, 8, 1)]
void csRowSpans(uint3 id : SV_DispatchThreadID) {
    if (id.x >= WORK || id.y >= WORK) return;
    if (!slotBit(featTex.Load(int3(id.xy, 0)))) return;
    uint l = labelIn.Load(int3(id.xy, 0));
    if (!l) return;
    uint r = (slotBase() + (l - 1u)) * WORK + id.y;
    InterlockedMin(uSpMin[r], id.x);
    InterlockedMax(uSpMax[r], id.x + 1u);
}

// ============================================================================
// csFill1..7: 通用填充 — 目标=对应寄存器 (值=FILLVAL, 数量=FILLCNT)
//   (u0=特征纹理全区域写, 无需填充)
// ============================================================================
[numthreads(256, 1, 1)]
void csFill1(uint3 id : SV_DispatchThreadID) {
    if (id.x < (uint)FILLCNT) uMisc[(uint)FILLOFF + id.x] = (uint)FILLVAL;
}
[numthreads(256, 1, 1)]
void csFill2(uint3 id : SV_DispatchThreadID) {
    if (id.x < (uint)FILLCNT) uCand[id.x] = uint4(FILLVAL, FILLVAL, FILLVAL, FILLVAL);
}
[numthreads(256, 1, 1)]
void csFill3(uint3 id : SV_DispatchThreadID) {
    if (id.x < (uint)FILLCNT) uCell[id.x] = (uint)FILLVAL;
}
[numthreads(256, 1, 1)]
void csFill5(uint3 id : SV_DispatchThreadID) {
    if (id.x < (uint)FILLCNT) uStatsE[id.x] = (uint)FILLVAL;
}
[numthreads(256, 1, 1)]
void csFill6(uint3 id : SV_DispatchThreadID) {
    if (id.x < (uint)FILLCNT) uSpMin[id.x] = (uint)FILLVAL;
}
[numthreads(256, 1, 1)]
void csFill7(uint3 id : SV_DispatchThreadID) {
    if (id.x < (uint)FILLCNT) uSpMax[id.x] = (uint)FILLVAL;
}
