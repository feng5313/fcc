// ============================================================================
// cs_recog_b.hlsl — #1694 v10 GPU识别 管线B (分型/树干曲线/树冠封闭曲线/
//                   草叶垂柳枝条链)
//  (管线A: cs_recog_a.hlsl — 特征/种子/JFA/聚合/行跨度)
//
// 输出 = 风主 #8086 物理数据模型:
//   kind0 树干:  1条曲线 (根→冠底中心线, 带半宽)
//   kind1 树冠:  1条封闭曲线包围树冠 (行凸包裂缝多边形, 精确匹配像素轮廓)
//   kind2 垂柳枝条 / kind3 草茎叶: 1条曲线带宽度
// ============================================================================
#define WORK    1024
#define MAXCAND 32768
#define MAXSEED 1024
#define MAXCURVE 6144
#define MAXPT   (1 << 20)
#define MAXRUN  131072    // r9: 局部峰60%阈浅谷拆分 → 游程数暴涨 (旧65536
                          //   会截断草甸底部拆分段)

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
#define SLOT     r1.x
#define GHI      r1.y   // 绿优势种子门 (r10 列扫描叶尖轮廓用, 同管线A)
#define GLO      r1.z
#define MINCELLS r2.z
#define CHMIN    r4.x
#define CHSTEP   r4.y
#define CTMAX    r4.z
#define TRSTEP   r4.w
#define WMAXHW   r5.x
#define AMPQ     r5.w   // 纹理幅值门限 (与管线A一致)

// ── SRV ────────────────────────────────────────────────────────────────
Texture2D<uint> featTex      : register(t3);   // 打包特征 (见管线A工具注释)
StructuredBuffer<uint>   spanMinRd : register(t6);
StructuredBuffer<uint>   spanMaxRd : register(t7);
StructuredBuffer<uint>   statsRd   : register(t8);  // 10 uint/seed
StructuredBuffer<uint4>  runRd     : register(t9);
StructuredBuffer<uint>   runPrevRd : register(t10);
StructuredBuffer<uint>   rowOffRd  : register(t11); // WORK+1
StructuredBuffer<float4> entRd     : register(t12); // EntityG 4×float4
StructuredBuffer<uint>   tipsRd   : register(t13); // 叶尖段索引 (csTips GPU 提取)
StructuredBuffer<uint>   childCntRd : register(t14); // 段子计数 (csStitch 累计)

// uAux(r25): 复用寄存器槽4 的通用辅助缓冲 (旧 uRowCnt 声明并入此名) —
//   csRunCount/csRowPrefix 期绑 bRowCnt (每行子游程数), csStitch 期绑
//   bChildCnt (段子计数原子累计), csTips 期绑 bTips (叶尖紧凑输出)。
//   D3D11 UAV 绑定按 dispatch 动态换, 寄存器声明按核独立, 单声明无冲突。
RWStructuredBuffer<uint> uAux : register(u4);

// ── UAV (8个: u0..u7) ──────────────────────────────────────────────────
RWStructuredBuffer<uint>   uMisc   : register(u0);
// uMisc: [4]ptCnt [5]hdrCnt [10]诊断:最大实体面积 [11]剔:area不足
//        [12]剔:行稀疏 [13]轮廓keep到达 [14]轮廓发出 [15]剔:绿优势低/fill弥散
//        [26]叶尖计数(csTips)
RWStructuredBuffer<float4> uEnt    : register(u1);  // 1024×4 float4 实体
RWStructuredBuffer<int4>   uCHdr   : register(u2);  // 曲线头 MAXCURVE
RWStructuredBuffer<float4> uCPt    : register(u3);  // 曲线点 MAXPT
RWStructuredBuffer<uint>   uRowOff : register(u5);  // WORK+1
RWStructuredBuffer<uint4>  uRun    : register(u6);  // MAXRUN
RWStructuredBuffer<uint>   uRunPrev: register(u7);  // MAXRUN

// ── 工具 (特征打包同管线A: lum|grn+128<<8|yel+128<<16|slotbits+ampQ<<2) ──
float featLum(uint p)   { return (float)(p & 255u); }
float featGreen(uint p) { return (float)((p >> 8) & 255u) - 128.0; }
uint  featBits(uint p)  { return (p >> 24) & 255u; }
uint  featAmpQ(uint p)  { return (featBits(p) >> 2) & 63u; }
// slotBit = 槽掩码 AND 纹理可信 (与管线A统一: 树干采样/游程链只走真实植被;
//   纹理阈亮度自适应 — 暗森林保护, 见管线A slotBit 注释)
bool  slotBit(uint p) {
    if ((featBits(p) & (SLOT < 0.5 ? 1u : 2u)) == 0u) return false;
    float thr = max(AMPQ, featLum(p) * 0.05);
    return featAmpQ(p) >= (uint)clamp(thr, 0.0, 63.0);
}
uint  slotBase()          { return SLOT < 0.5 ? 0u : 1024u; }
uint  slotId()            { return SLOT < 0.5 ? 0u : 1u; }


// 预留曲线点区段: 返回起始索引; 容量满 → -1
int reservePts(uint n) {
    uint old;
    InterlockedAdd(uMisc[4], n, old);
    if (old + n > MAXPT) {
        InterlockedAdd(uMisc[4], -(int)n);
        InterlockedAdd(uMisc[22], 1u);          // 诊断: 点容量拒
        return -1;
    }
    return (int)old;
}
bool appendHdr(int start, uint n, uint kindSpecies, uint slot) {
    uint old;
    InterlockedAdd(uMisc[5], 1, old);
    if (old >= MAXCURVE) {
        InterlockedAdd(uMisc[5], -1);
        InterlockedAdd(uMisc[23], 1u);          // 诊断: 头容量拒
        return false;
    }
    uCHdr[old] = int4(start, (int)n, (int)kindSpecies, (int)slot);
    return true;
}
void writeCurve(in float4 pts[32], uint n, uint kind, uint species) {
    if (n < 2u) {
        InterlockedAdd(uMisc[24], 1u);          // 诊断: 点数<2
        return;
    }
    int s = reservePts(n);
    if (s < 0) return;
    [loop] for (uint k = 0; k < n; k++) uCPt[s + k] = pts[k];
    appendHdr(s, n, kind * 16u + species, slotId());
}
// 行宽 (无效行=0)
uint rowWidth(uint base, uint row) {
    uint mn = spanMinRd[base * WORK + row], mx = spanMaxRd[base * WORK + row];
    return (mx == 0u || mx <= mn) ? 0u : mx - mn;
}
// 行内最近 on 像素及其连续段半宽 (工作px; 无 on → x=-1) — 树干物理采样
// (x 扫描与段扩展均带绝对保险丝 ≤1100 步: 数据损坏也不会长跑)
float4 rowOn(uint base, uint row, uint fromX) {
    if (row >= WORK) return float4(-1, 0, 0, 0);
    uint mn = spanMinRd[base * WORK + row], mx = spanMaxRd[base * WORK + row];
    if (mx <= mn || mx == 0u) return float4(-1, 0, 0, 0);
    if (mn >= WORK || mx > WORK) return float4(-1, 0, 0, 0);
    int best = -1; uint bestD = 0xFFFFFFFFu;
    uint guard = 0;
    [loop] for (uint x = mn; x < mx && guard < 1100u; x++, guard++) {
        if (!slotBit(featTex.Load(int3(x, row, 0)))) continue;
        uint d = (x > fromX) ? x - fromX : fromX - x;
        if (d < bestD) { bestD = d; best = (int)x; }
    }
    if (best < 0) return float4(-1, 0, 0, 0);
    int a = best, b = best + 1;                      // 含 best 的连续 on 段
    [loop] while (a > (int)mn &&
                  slotBit(featTex.Load(int3(a - 1, row, 0))) &&
                  (uint)(best - a) < 1100u) a--;
    [loop] while (b < (int)mx &&
                  slotBit(featTex.Load(int3(b, row, 0))) &&
                  (uint)(b - best) < 1100u) b++;
    return float4((float)best, (float)(b - a) * 0.5f, 0, 0);
}

// ============================================================================
// csClassify: 行宽剖面 → crownV/锥度/干柱 → 树种/草种判别 + 树干物理曲线
//   阈值 = CPU v9.1 离线校准值 (松=锥形三角冠 coneT>1.45, 柳=亮黄绿
//   ymean>24, 阔叶=圆冠 fill>0.55, 灌木=宽扁贴地; 芦苇=高瘦 aspect>2.6,
//   苜蓿=致密团 fill>0.72, 短叶=贴地薄层 hU<0.015, 长叶=其余)
// ============================================================================
[numthreads(64, 1, 1)]
void csClassify(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    if (i >= MAXSEED) return;
    uint base = slotBase() + i;
    uint sb = base * 10u;                       // 每 seed 10 个字段的扁平索引
    uint area = statsRd[sb + 0];
    uint prevMax;
    InterlockedMax(uMisc[10], min(area, 0xFFFFFFFEu), prevMax);
    if (area < (uint)MINCELLS) {
        if (area > 0u) InterlockedAdd(uMisc[11], 1u);   // 空种子槽位不计数
        uEnt[base * 4u + 2u] = float4(0, 0, 0, 0);          // keep=0
        return;
    }
    uint minX = statsRd[sb + 3], maxX = statsRd[sb + 4] - 1u;   // 存储为+1
    uint minY = statsRd[sb + 5], maxY = statsRd[sb + 6] - 1u;   // → 含端行号
    if (maxY <= minY || maxX <= minX) {
        InterlockedAdd(uMisc[11], 1u);
        uEnt[base * 4u + 2u] = float4(0, 0, 0, 0);
        return;
    }
    // ── 主连续带 (#1694 三轮根治): Voronoi 域=全图剖分, 域的 slotBit 像素
    //   不连续 (远端杂散像素拉大 bbox → 行覆盖失真, 97% 实体被行稀误杀).
    //   实体主体 = 自根向上扫连续 nonEmpty 带 (空行间隙≤2 容忍), 带外忽略 ──
    uint bandTop = minY;
    {
        int gap = 0;
        bool started = false;
        [loop] for (int r = (int)maxY; r >= (int)minY; r--) {
            uint w = rowWidth(base, (uint)r);
            if (w > 0u) { started = true; gap = 0; bandTop = (uint)r; }
            else if (started) { if (++gap > 2u) break; }
        }
    }
    uint bandRows = maxY - bandTop + 1u;
    if (bandRows < 6u) {
        InterlockedAdd(uMisc[12], 1u);
        uEnt[base * 4u + 2u] = float4(0, 0, 0, 0);          // keep=0
        return;
    }
    // ── 行宽剖面: 峰宽/锥度/冠底行 (带内, 自底向上首个 ≥45% 峰宽) ──
    uint peakW = 0;
    uint nonEmpty = 0;                                  // 带内非空行数
    [loop] for (uint r = bandTop; r <= maxY; r++) {
        uint w = rowWidth(base, r);
        peakW = max(peakW, w);
        if (w > 0u) nonEmpty++;
    }
    uint hpx = bandRows;
    // 带内行覆盖 <40% = 杂散碎片 → 剔除 (#1694: 33%挡不住, 50%误杀密林)
    if (nonEmpty * 5u < hpx * 2u) {
        InterlockedAdd(uMisc[12], 1u);
        uEnt[base * 4u + 2u] = float4(0, 0, 0, 0);      // keep=0
        return;
    }
    float wUp = 0, wLo = 0;
    [loop] for (uint r = bandTop; r <= maxY; r++) {
        float w = rowWidth(base, r);
        if (r < bandTop + hpx / 2u) wUp += w; else wLo += w;
    }
    uint nU = hpx / 2u, nL = hpx - nU;
    wUp = nU ? wUp / nU : 0.0f;
    wLo = nL ? wLo / nL : 0.0f;
    float coneT = wUp > 0.5f ? wLo / wUp : 1.0f;
    uint crownRow = bandTop;
    [loop] for (uint r = maxY; r > bandTop; r--)
        if (rowWidth(base, r) >= peakW * 45u / 100u) { crownRow = r; break; }
    // ── 几何/光谱特征 ──
    float inv = 1.0 / WORK;
    float cx = (statsRd[sb + 1] + 0.5f) / area * inv;
    float cy = (statsRd[sb + 2] + 0.5f) / area * inv;
    // 带内 x 极值 (全域极值被远端杂散像素污染 → fill/aspect/宽失真)
    uint bMinX = 0xFFFFFFFFu, bMaxX = 0;
    [loop] for (uint r = bandTop; r <= maxY; r++) {
        uint mn = spanMinRd[base * WORK + r], mx = spanMaxRd[base * WORK + r];
        if (mx == 0u || mx <= mn) continue;
        bMinX = min(bMinX, mn);
        bMaxX = max(bMaxX, mx);
    }
    if (bMaxX <= bMinX) {
        InterlockedAdd(uMisc[12], 1u);
        uEnt[base * 4u + 2u] = float4(0, 0, 0, 0);
        return;
    }
    // 植被门控: 实体平均绿优势 < 10 = 天空/岩石/水面聚合 (#1694 fb审计:
    //   用户线框盖住天空时, 天空像素被 Voronoi 聚合成"树冠"包住天空 — 垃圾)
    float gmean = (float)statsRd[sb + 9] / (float)area - 128.0f;
    // 域弥散: fill<0.10 = 带内像素极稀疏且分散 (碎片 Voronoi 域), 轮廓必然
    //   跨 mask 空洞 → 剔除 (#1694 二轮审计)
    float bbox = (float)hpx * (float)(bMaxX - bMinX + 1u);
    float fillPre = area / max(bbox, 1.0f);
    if (gmean < 10.0f || fillPre < 0.10f) {
        InterlockedAdd(uMisc[15], 1u);
        uEnt[base * 4u + 2u] = float4(0, 0, 0, 0);          // keep=0
        return;
    }
    float rootY = (maxY + 0.5f) * inv;
    float vTop  = (bandTop + 0.5f) * inv;               // 带顶=冠顶 (杂散剔除后)
    float hU = hpx * inv;
    float wU = (bMaxX - bMinX) * inv;
    float fill = fillPre;                                // 同一式 (含+1防除0)
    float meanL = statsRd[sb + 7] / (float)area;
    float ymean = statsRd[sb + 8] / (float)area - 128.0f;
    float aspect = (hpx * IMGH) / max((float)(bMaxX - bMinX) * IMGW, 1.0f);
    uint trunkRows = maxY - crownRow;
    // ── 分型 (#8053, CPU v9.1 阈值; 二轮审计收紧) ──
    //   柳树: 真柳=中大型宽冠+明显黄绿+锥度低 (山脊矮草甸 yell 噪声排除:
    //   ymean 24→32, 加 hU/aspect 下限)
    uint sp;
    if (SLOT < 0.5f) {
        if (hU < 0.045 && aspect < 0.62 && fill > 0.50 &&
            trunkRows * inv < hU * 0.35f)                          sp = 3;
        else if (ymean > 32.0 && meanL > 55.0 && coneT < 1.10 &&
                 hU > 0.05 && aspect < 1.6)                        sp = 1;
        else if (coneT > 1.45 && aspect > 0.8)                     sp = 0;
        else if (fill > 0.55 && aspect > 0.55 && aspect < 1.7)     sp = 2;
        else sp = (coneT > 1.2) ? 0u : 2u;
    } else {
        if (aspect > 2.6 && hU > 0.028)                            sp = 6;
        else if (fill > 0.72 && hU < 0.022)                        sp = 7;
        else if (hU < 0.015)                                       sp = 5;
        else                                                       sp = 4;
    }
    // ── 树干探测 (#8053): 冠底以下各行中轴均值 (干 = 根部真正锚) ──
    float trunkX = cx, rootX = cx;
    bool grounded = trunkRows <= 1u;      // 冠落地型(松): 干藏在冠下
    if (!grounded) {
        float tSum = 0; uint tN = 0;
        [loop] for (uint r = crownRow; r <= maxY; r++) {
            uint mn = spanMinRd[base * WORK + r], mx = spanMaxRd[base * WORK + r];
            if (mx == 0u || mx <= mn) continue;
            tSum += (mn + mx) * 0.5f; tN++;
        }
        if (tN > 0) trunkX = tSum / tN * inv;
    } else {
        trunkX = cx; rootX = cx;          // 根锚=冠底中轴 (不延伸进背景)
    }
    // ── 树干物理曲线 (kind0: 根→冠底 中心线带半宽) ──
    //  自底向上扫连续实心段 (#8086 匹配像素轮廓): 干轴=行内最近 on 像素,
    //  半宽=该处连续 on 段一半; 连续 3 采样行无 on 像素 → 干顶(冠底).
    //  曲线点 100% 落在槽 mask 内; 根端=干底, 实体根锚同步该位置.
    //  (局部数组 32: 老版 NVIDIA 驱动 JIT 对 CS 大局部数组+动态索引有
    //   已知 device-hung 缺陷 #1694, 2080B→512B 降低触发面)
    float4 pts[32]; uint np = 0;
    if (!grounded) {
        // 根端: 自底向上最多回退4行找 span 有效行. rowOn 失败不兜底
        //   (均值/质心坐标偏离像素, 违反 #8086 匹配像素轮廓)
        int rootRow = -1;
        float4 g = float4(-1, 0, 0, 0);
        [loop] for (uint k = 0u; k < 4u; k++) {
            uint rr = (maxY >= k) ? maxY - k : 0u;
            float4 s = rowOn(base, rr, (uint)(trunkX * WORK));
            if (s.x >= 0.0f) { rootRow = (int)rr; g = s; break; }
            if (rr == 0u) break;
        }
        if (rootRow >= 0) {
            rootX = g.x * inv;
            pts[np++] = float4(rootX, (rootRow + 0.5f) * inv, g.y * inv, 0);
            uint miss = 0;
            uint guard = 0;
            uint r = (uint)rootRow;
            [loop] while (np < 30u && miss < 3u && guard < 1100u) {
                guard++;
                if (r <= minY + 1u) break;
                r = (r > minY + (uint)TRSTEP) ? r - (uint)TRSTEP : minY;
                float4 s2 = rowOn(base, r, (uint)(trunkX * WORK));
                if (s2.x < 0.0f) { miss++; continue; }  // 空洞行
                miss = 0;
                pts[np++] = float4(s2.x * inv, (r + 0.5f) * inv,
                                   s2.y * inv, 0);
            }
        }
    } else {
        // 冠落地型(松): 干=冠底中轴短竖线 — 逐行向上采 on 点 (每点100%
        //   在mask内); 底/顶两点斜连线会横穿树冠 (#8104 视觉审计)
        float4 g = rowOn(base, maxY, (uint)(cx * WORK));
        if (g.x >= 0.0f) {
            pts[np++] = float4(g.x * inv, (maxY + 0.5f) * inv, g.y * inv, 0);
            [loop] for (uint k2 = 1u; k2 <= 4u && np < 30u; k2++) {
                if (maxY < k2) break;
                float4 t = rowOn(base, maxY - k2, (uint)g.x);
                if (t.x < 0.0f) break;
                pts[np++] = float4(t.x * inv, (maxY - k2 + 0.5f) * inv,
                                   t.y * inv, 0);
                if (k2 >= 3u) break;        // 短竖干 ≥3 行即止
            }
        }
    }
    // 树干曲线仅森林槽 (#8086: 草的物理数据 = 草叶链曲线 kind3, 无树干)
    if (SLOT < 0.5f && np >= 2u) writeCurve(pts, np, 0u, sp);
    // ── 实体输出 (与 dx11_sway A/B 表同布局: GPU 摆动直接消费) ──
    uEnt[base * 4u + 0u] = float4(cx, cy, rootX, rootY);
    uEnt[base * 4u + 1u] = float4(vTop, crownRow * inv, wU * 0.5f, (float)area);
    uEnt[base * 4u + 2u] = float4(trunkX, crownRow * inv, (float)sp, 1.0f);
    uEnt[base * 4u + 3u] = float4(coneT, fill, meanL, ymean);
}

// ============================================================================
// csContour: 树冠封闭曲线 (kind1) = 行span并集的阶梯多边形 — 左缘下行 +
//   右缘上行, span 变化处落 垂直+水平 角点, 多边形精确等于各行 span 矩形
//   并集 (#8086: 封闭曲线包围树冠, 贴合像素轮廓)
// ============================================================================
[numthreads(64, 1, 1)]
void csContour(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    if (i >= MAXSEED) return;
    uint base = slotBase() + i;
    float4 c = entRd[base * 4u + 2u];
    if (c.w < 0.5f) return;                                 // 未保留
    if (c.z > 3.5f) return;   // 草种无冠轮廓 (草物理数据=草叶链 kind3, #8086)
    InterlockedAdd(uMisc[13], 1u);                          // 诊断: keep通过
    // 带内行范围: vTop(带顶)=主连续带上界 (stats minY 含远端杂散像素行);
    // stats maxY 含端
    float4 b4 = entRd[base * 4u + 1u];
    uint minY = (uint)(b4.x * WORK + 0.5f);
    uint maxY = statsRd[base * 10u + 6] - 1u;
    // 轮廓内缩 (#8104: 线框外无物理数据 — 阶梯轮廓缩 2 工作像素, 贝塞尔
    //   切角/采样永不越线框; 顶底各缩 1 行)
    if (maxY <= minY + 3u) return;
    minY += 1u;
    maxY -= 1u;
    if (maxY <= minY) return;
    float inv = 1.0 / WORK;
    // 容量按实体带宽定 (#1694: MAXSEED 512→1024 一棵一棵后, 固定
    //   4×CTMAX 冠预留 2004 点/冠 × 700 树 = 1.4M > MAXPT 1M 会爆;
    //   实际角点数 ≤ 4×带行数+8, 带宽 clamp 4×CTMAX+4)
    uint cap = min(4u * (maxY - minY + 1u) + 8u,
                   4u * (uint)CTMAX + 4u);
    int s = reservePts(cap);
    if (s < 0) return;
    uint n = 0;
    uint prevMn = 0xFFFFFFFFu, prevMx = 0xFFFFFFFFu;
    // 左缘阶梯下行: mn 变化行界落 垂直+水平 角点
    // (写点与 n 自增分开: HLSL 对 s+n++ 副作用顺序无明确定义)
    [loop] for (uint r = minY; r <= maxY && n < cap - 6u; r++) {
        // 行span 3行中值 (空行邻居钳位为当前行): 单行mask离群毛刺不再形成
        //   深锯齿凹角, 真实形态凹凸(≥2行宽)保留 (#8104 乱线根治)
        uint rm = max(r - 1u, minY), rp2 = min(r + 1u, maxY);
        uint b0 = spanMinRd[base * WORK + r];
        uint am0 = spanMinRd[base * WORK + rm];
        uint ap0 = spanMinRd[base * WORK + rp2];
        uint b1 = spanMaxRd[base * WORK + r];
        uint am1 = spanMaxRd[base * WORK + rm];
        uint ap1 = spanMaxRd[base * WORK + rp2];
        if (am1 == 0u || am1 <= am0) am0 = b0;              // 左邻空行
        if (ap1 == 0u || ap1 <= ap0) ap0 = b0;              // 右邻空行
        uint mn0 = max(min(am0, b0), min(max(am0, b0), ap0));
        uint mx0 = max(min(am1, b1), min(max(am1, b1), ap1));
        if (mx0 == 0u || mx0 <= mn0) continue;              // 空行
        uint mn = mn0 + 2u;                                 // 左缘内缩 2px
        if (mx0 - 2u <= mn) continue;                       // 窄行内缩后无效
        if (prevMn == 0xFFFFFFFFu) {                        // 首有效行: 左上角
            uCPt[s + n] = float4((float)mn * inv, (float)r * inv, 0, 0);
            n++;
        } else if (mn != prevMn) {
            uCPt[s + n] = float4((float)prevMn * inv, (float)r * inv, 0, 0);
            n++;
            uCPt[s + n] = float4((float)mn * inv, (float)r * inv, 0, 0);
            n++;
        }
        prevMn = mn;
    }
    if (prevMn != 0xFFFFFFFFu && n < cap - 5u) {            // 左下角收底
        uCPt[s + n] = float4((float)prevMn * inv,
                             (float)(maxY + 1u) * inv, 0, 0);
        n++;
    }
    // 右缘阶梯上行: mx 变化处在上带底界 y=r2+1 落 垂直+水平 角点
    [loop] for (uint r2 = maxY + 1u; r2 > minY && n < cap - 4u; ) {
        r2--;
        uint rm2 = max(r2 - 1u, minY), rp3 = min(r2 + 1u, maxY);
        uint c0 = spanMinRd[base * WORK + r2];
        uint cm0 = spanMinRd[base * WORK + rm2];
        uint cp0 = spanMinRd[base * WORK + rp3];
        uint c1 = spanMaxRd[base * WORK + r2];
        uint cm1 = spanMaxRd[base * WORK + rm2];
        uint cp1 = spanMaxRd[base * WORK + rp3];
        if (cm1 == 0u || cm1 <= cm0) cm0 = c0;              // 邻行空
        if (cp1 == 0u || cp1 <= cp0) cp0 = c0;
        uint mn2 = max(min(cm0, c0), min(max(cm0, c0), cp0));
        uint mx0 = max(min(cm1, c1), min(max(cm1, c1), cp1));
        if (mx0 == 0u || mx0 <= mn2) continue;              // 空行
        uint mx = mx0 - 2u;                                 // 右缘内缩 2px
        if (mx <= mn2 + 2u) continue;                       // 窄行内缩后无效
        if (prevMx == 0xFFFFFFFFu) {                        // 首有效行: 右下角
            uCPt[s + n] = float4((float)mx * inv,
                                 (float)(r2 + 1u) * inv, 0, 0);
            n++;
        } else if (mx != prevMx) {
            uCPt[s + n] = float4((float)prevMx * inv,
                                 (float)(r2 + 1u) * inv, 0, 0);
            n++;
            uCPt[s + n] = float4((float)mx * inv,
                                 (float)(r2 + 1u) * inv, 0, 0);
            n++;
        }
        prevMx = mx;
    }
    if (prevMx != 0xFFFFFFFFu && n < cap - 3u) {            // 右上角收顶
        uCPt[s + n] = float4((float)prevMx * inv, (float)minY * inv, 0, 0);
        n++;
    }
    if (n >= 5u) {   // 最小闭合=左缘2+收底+右缘2+收顶+闭合 (均匀窄带无变点)
        uCPt[s + n] = uCPt[s];                              // 闭合回起点
        n++;
        // 不归还容量: 并发归还使 ptCnt 计数器回退, 后续 reserve 复用高位区间,
        // 已发头的 start+n 会超过回退后的 ptCnt 被 CPU 丢弃 (点容量充裕)
        appendHdr(s, n, 1u * 16u + (uint)(c.z + 0.5f), slotId());
        InterlockedAdd(uMisc[14], 1u);                      // 诊断: 发出轮廓
    }
}
// ============================================================================
// 草叶: 行域游程拆分 + 叶尖驱动回溯链 (#1694 r13 — 列域法/旧链法均废弃)
//   r12 列域上轮廓法实测: 横向连绵密草丛 → 段=横向带 → 曲线成水平短线
//   (与叶片方向正交)。行域法方向正确 (链=根→尖竖向路径), r8/r9 失败在
//   链接图结构: 底部密草行内段横向紧邻 → 链接成网, chainNext 单子遍历
//   丢分支 + 巨链。r13: csStitch 构父子网 (唯一父) + csChainCnt 子计数
//   (原子累计入段表 w 字段); 叶尖 = 无子段 (下行死端); 每叶尖沿 runPrev
//   回溯至链头 = 完整 根→尖 路径 = 1 条曲线。多尖共茎 → 多条完整路径
//   (茎段共享), 零分支丢失。点序反转 → pts[0]=根 (风主: root=底部端点)。
// ============================================================================
// r25 脊响应判据: 叶片可见中线 = 横向亮脊 (2阶导极大)。r13-r24 全系列
//   教训: 阈"绿强度≥局部峰k%"在缠结亮丛内大片过阈 → 段=整丛横切宽块 →
//   链游走不贴叶。改为 脊响应 = 2G[x]-G[x-2]-G[x+2] ≥ kRidgeMin 且
//   G[x]≥GLO-2: 段=叶片亮脊横截面 (1-3px), 宽丛内只在真中线处成段,
//   链天然沿叶片中线走。阈值 8/255: 亮叶间浅暗谷 (G 55/45/55→20) 可拆,
//   均匀亮区响应≈0 不拆。
bool bladeRidge(int x, int y) {
    int c = (int)featGreen(featTex.Load(int3(x, y, 0)));
    if (c < (int)GLO - 2) return false;
    int xl = x > 2 ? x - 2 : 0;
    int xr = x < (int)WORK - 3 ? x + 2 : (int)WORK - 3;
    int l = (int)featGreen(featTex.Load(int3(xl, y, 0)));
    int r = (int)featGreen(featTex.Load(int3(xr, y, 0)));
    return 2 * c - l - r >= 8;
}
uint bladeSplitN(uint x0, uint x1, uint y) {
    if (SLOT < 0.5f || x1 <= x0) return x1 > x0 ? 1u : 0u;
    uint cnt = 0;
    bool inB = false;
    [loop] for (uint x = x0; x < x1; x++) {
        bool b = bladeRidge((int)x, (int)y);
        if (b && !inB) { cnt++; inB = true; }
        else if (!b) inB = false;
    }
    return cnt;
}
// 第 s 个子游程边界 [bx0,bx1) (与 bladeSplitN 同一遍扫描规则 → 行前缀和
//   一致)。段=连续脊像素横截面, 半宽=段宽/2 (真实叶片可见宽度)。
bool bladeSub(uint x0, uint x1, uint y, uint s, out uint bx0, out uint bx1) {
    uint cnt = 0;
    bool inB = false;
    uint segStart = 0;
    [loop] for (uint x = x0; x < x1; x++) {
        bool b = bladeRidge((int)x, (int)y);
        if (b && !inB) {
            if (cnt == s) { bx0 = x; inB = true; }
            else inB = true;
        } else if (!b && inB) {
            if (cnt == s) { bx1 = x; return true; }
            cnt++;
            inB = false;
        }
    }
    if (inB && cnt == s && x1 > x0) { bx1 = x1; return true; }
    return false;
}

// csRunCount: 每行拆分后子游程数 → uAux (槽4=bRowCnt)
[numthreads(64, 1, 1)]
void csRunCount(uint3 id : SV_DispatchThreadID) {
    uint y = id.x;
    if (y >= WORK) return;
    uint cnt = 0;
    bool inRun = false;
    uint x0 = 0;
    [loop] for (uint x = 0; x < WORK; x++) {
        bool b = slotBit(featTex.Load(int3(x, y, 0)));
        if (b && !inRun) { x0 = x; inRun = true; }
        else if (!b && inRun) {
            cnt += bladeSplitN(x0, x, y);
            inRun = false;
        }
    }
    if (inRun) cnt += bladeSplitN(x0, WORK, y); // 游程延伸到行尾
    uAux[y] = cnt;                              // 槽4=bRowCnt
}

// csRowPrefix: 行前缀和 → uRowOff[0..WORK]
[numthreads(1, 1, 1)]
void csRowPrefix() {
    uint sum = 0;
    [loop] for (uint y = 0; y < WORK; y++) {
        uRowOff[y] = sum;
        sum += uAux.Load(y);
    }
    uRowOff[WORK] = min(sum, MAXRUN);
}

// csRunEmit: 每 RUN 一线程; 二分定位行 → 走行找第 nth 子游程 (与 Count
//   同规则) → 段表 uRun[t]={sx0,sx1,y,子计数0}
[numthreads(64, 1, 1)]
void csRunEmit(uint3 id : SV_DispatchThreadID) {
    uint t = id.x;
    uint total = rowOffRd[WORK];
    if (t >= total || t >= MAXRUN) return;
    uint lo = 0, hi = WORK;
    [loop] while (lo + 1u < hi) {
        uint mid = (lo + hi) / 2u;
        if (rowOffRd[mid] <= t) lo = mid; else hi = mid;
    }
    uint y = lo;
    uint nth = t - rowOffRd[y];
    bool inRun = false;
    bool found = false;
    uint sx0 = 0, sx1 = 0;
    uint x0 = 0, seen = 0;
    [loop] for (uint x = 0; x < WORK && !found; x++) {
        bool b = slotBit(featTex.Load(int3(x, y, 0)));
        if (b && !inRun) { x0 = x; inRun = true; }
        else if (!b && inRun) {
            uint k = bladeSplitN(x0, x, y);
            if (nth < seen + k) {
                bladeSub(x0, x, y, nth - seen, sx0, sx1);
                found = true;
            }
            seen += k;
            inRun = false;
        }
    }
    if (!found && inRun) {                      // 游程延伸到行尾
        uint k = bladeSplitN(x0, WORK, y);
        if (nth < seen + k) {
            bladeSub(x0, WORK, y, nth - seen, sx0, sx1);
            found = true;
        }
    }
    if (found) uRun[t] = uint4(sx0, sx1, y, 0u);      // 循环外唯一一次写
}

// csStitch: 与上一行子游程链接 (唯一父 → uRunPrev)。双判据 (r8):
//   重叠≥最短边50% OR 中心距 ≤ (宽N+宽P)/2+2px 且绝对上限 6px。
//   r14 关键修复: 无绝对上限时宽段(半宽和 20px+)把横移 10px 的不相干
//   段全链上 → 仅 26 条巨链, 每链挂 ~447 个碎段端点全部当"叶尖"重复
//   回溯输出; 6px 绝对上限 = 叶间间隙判据, 间隙>6px 视为不同叶正确
//   断链 → 每片草叶独立成链。合法段中取重叠最大者; 无重叠合法段时
//   取中心距最近者。
//   r13: 段表读改 uRun UAV 自读 (bRun 不绑 SRV 无 hazard)。
[numthreads(64, 1, 1)]
void csStitch(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    if (i >= rowOffRd[WORK]) return;
    uint4 rn = uRun[i];
    if (rn.z == 0u) { uRunPrev[i] = 0xFFFFFFFFu; return; }
    uint lo = rowOffRd[rn.z - 1u], hi = rowOffRd[rn.z];
    int cN = (int)(rn.x + rn.y) / 2;
    int wN = (int)(rn.y - rn.x);
    uint best = 0xFFFFFFFFu;
    int bestOv = 0;
    int bestCd = 0x7fffffff;
    [loop] for (uint j = lo; j < hi && j < MAXRUN; j++) {
        uint4 rp = uRun[j];
        int ov = (int)min(rn.y, rp.y) - (int)max(rn.x, rp.x);
        int cP = (int)(rp.x + rp.y) / 2;
        int wP = (int)(rp.y - rp.x);
        int cd = cN > cP ? cN - cP : cP - cN;
        // r25: 脊段纤细 (1-3px), 绝对上限 6px→3px — 6px 会把 3px 间距的
        //   相邻平行叶并成一条链; 3px 容 45° 斜叶每行 1px 横移+弧叶 2px。
        int slack = min((wN + wP) / 2 + 2, 3);
        bool ok = (ov * 2 >= (int)min(rn.y - rn.x, rp.y - rp.x))
               || (cd <= slack);
        if (!ok) continue;
        if (ov > 0 && ov > bestOv) { bestOv = ov; best = j; }
        else if (ov <= 0 && best == 0xFFFFFFFFu && cd < bestCd) {
            bestCd = cd; best = j;
        }
    }
    uRunPrev[i] = best;
    // r25: 子计数 GPU 并行统计 — 专用 uAux 缓冲 (cpp 绑 uChildCnt 到槽4),
    //   不再用 uRun[p].w (老 NVIDIA 驱动对 uint4 分量原子累计失效历史) 也不
    //   走 CPU 回读 (#8112 纯 GPU 并行)。
    if (best != 0xFFFFFFFFu) InterlockedAdd(uAux[best], 1u);
}

// csTips(槽4绑uTips): 叶尖提取 GPU 并行 — 叶尖 = 无子段 (子计数0, 含无子
//   链尾)。原子紧凑写入 uAux, 计数入 uMisc[26] (cpp 回读后作 csChainEmit
//   dispatch 规模)。与 r13 CPU 回读方案等价, 纯 GPU (#8112)。
[numthreads(64, 1, 1)]
void csTips(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    if (i >= rowOffRd[WORK] || i >= MAXRUN) return;
    if (childCntRd[i] != 0u) return;
    uint old;
    InterlockedAdd(uMisc[26], 1u, old);
    if (old < 16384u) uAux[old] = i;
}

// csChainEmit(槽6): 叶尖驱动回溯 — 叶尖= 子计数0 (含无子链尾); 沿
//   runPrev 回溯至链头 → 完整 根→尖 路径。两遍回溯 (首遍计长 → 自适应
//   步长 ≤30 点), 点序反转 → pts[0]=根。多尖共茎 → 多条完整路径。
//   r25: 段=叶片亮脊横截面 (bladeRidge), 链=沿叶片中线的脊点列 → 曲线
//   贴合叶片可见弧线。诊断: uMisc[16]=到达 [17]=短径拒 [18]=绿门拒
//   [19]=点数拒
[numthreads(64, 1, 1)]
void csChainEmit(uint3 id : SV_DispatchThreadID) {
    uint k = id.x;
    if (k >= (uint)r5.z) return;                // r5.z=tipN (B期复用 FILLOFF)
    if (SLOT < 0.5f) return;                    // 森林槽无草叶曲线
    uint i = tipsRd[k];                         // 叶尖段索引 (csTips GPU 提取)
    if (i >= MAXRUN) return;
    InterlockedAdd(uMisc[16], 1u);              // 诊断: 到达
    float inv = 1.0 / WORK;
    // 首遍: 回溯计长
    uint len = 0;
    uint cur = i;
    [loop] while (len < 4u * WORK) {
        len++;
        uint p = runPrevRd[cur];
        if (p == 0xFFFFFFFFu || p >= MAXRUN) break;
        cur = p;
    }
    if (len < (uint)CHMIN) {
        InterlockedAdd(uMisc[17], 1u);          // 诊断: 短径拒
        return;
    }
    // 第二遍: 自适应步长取点 (尖→根), pts 反转 → 根在前
    uint step = max(1u, (len + 27u) / 28u);
    float4 rev[32];
    uint np = 0;
    uint seen = 0;
    cur = i;
    [loop] while (np < 30u && seen < len) {
        uint4 rc = runRd[cur];
        if (seen % step == 0u) {
            rev[np] = float4((rc.x + rc.y) * 0.5f * inv, (rc.z + 0.5f) * inv,
                             (rc.y - rc.x) * 0.5f * inv, 0);
            np++;
        }
        seen++;
        uint p = runPrevRd[cur];
        if (p == 0xFFFFFFFFu || p >= MAXRUN) break;
        cur = p;
    }
    if (np < 2u) {
        InterlockedAdd(uMisc[19], 1u);          // 诊断: 点数拒
        return;
    }
    // 绿优势门控 (路径点中心平均, 拒天空雾霭/水面残余)
    float gSum = 0;
    [loop] for (uint k2 = 0; k2 < np; k2++) {
        int gx = (int)(rev[k2].x * WORK);
        int gy = (int)(rev[k2].y * WORK);
        gx = min(max(gx, 0), (int)WORK - 1);
        gy = min(max(gy, 0), (int)WORK - 1);
        gSum += featGreen(featTex.Load(int3(gx, gy, 0)));
    }
    if (gSum / (float)np < GLO) return;
    // pts 反转 (根在前; root=底部端点 = v 最大端附近)
    float4 pts[32];
    [loop] for (uint k2 = 0; k2 < np; k2++) pts[k2] = rev[np - 1u - k2];
    // 种属归属: 最近草地实体 (路径中点)
    float midU = pts[np / 2u].x;
    float midV = pts[np / 2u].y;
    uint species;
    {
        float bd = 1e9;
        species = 4u;
        [loop] for (uint e = 1024u; e < 2048u; e++) {
            float4 cc = entRd[e * 4u + 2u];
            if (cc.w < 0.5f) continue;
            float4 a = entRd[e * 4u + 0u];
            float d = (midU - a.x) * (midU - a.x) + (midV - a.y) * (midV - a.y);
            if (d < bd) { bd = d; species = (uint)cc.z; }
        }
    }
    writeCurve(pts, np, 3u, species);
}
