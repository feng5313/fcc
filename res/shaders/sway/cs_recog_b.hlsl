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
#define MAXSEED 512
#define MAXCURVE 4096
#define MAXPT   (1 << 20)
#define MAXRUN  65536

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

// ── UAV (8个: u0..u7) ──────────────────────────────────────────────────
RWStructuredBuffer<uint>   uMisc   : register(u0);
// uMisc: [4]ptCnt [5]hdrCnt [10]诊断:最大实体面积 [11]剔:area不足
//        [12]剔:行稀疏 [13]轮廓keep到达 [14]轮廓发出 [15]剔:绿优势低/fill弥散
RWStructuredBuffer<float4> uEnt    : register(u1);  // 1024×4 float4 实体
RWStructuredBuffer<int4>   uCHdr   : register(u2);  // 曲线头 MAXCURVE
RWStructuredBuffer<float4> uCPt    : register(u3);  // 曲线点 MAXPT
RWStructuredBuffer<uint>   uRowCnt : register(u4);  // WORK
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
    float thr = max(AMPQ, featLum(p) * 0.07);
    return featAmpQ(p) >= (uint)clamp(thr, 0.0, 63.0);
}
uint  slotBase()          { return SLOT < 0.5 ? 0u : 512u; }
uint  slotId()            { return SLOT < 0.5 ? 0u : 1u; }

// 预留曲线点区段: 返回起始索引; 容量满 → -1
int reservePts(uint n) {
    uint old;
    InterlockedAdd(uMisc[4], n, old);
    if (old + n > MAXPT) { InterlockedAdd(uMisc[4], -(int)n); return -1; }
    return (int)old;
}
bool appendHdr(int start, uint n, uint kindSpecies, uint slot) {
    uint old;
    InterlockedAdd(uMisc[5], 1, old);
    if (old >= MAXCURVE) { InterlockedAdd(uMisc[5], -1); return false; }
    uCHdr[old] = int4(start, (int)n, (int)kindSpecies, (int)slot);
    return true;
}
// 写一条曲线 (pts 固定容量 32; 调用方保证 n ≤ 30)
void writeCurve(in float4 pts[32], uint n, uint kind, uint species) {
    if (n < 2u) return;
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
    uint cap = 4u * (uint)CTMAX + 4u;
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
// 草叶/垂柳枝条: 逐行游程 → 竖向链串接 → 带宽度中心线曲线
// ============================================================================
[numthreads(64, 1, 1)]
void csRunCount(uint3 id : SV_DispatchThreadID) {
    uint y = id.x;
    if (y >= WORK) return;
    uint cnt = 0;
    bool inRun = false;
    [loop] for (uint x = 0; x < WORK; x++) {
        bool b = slotBit(featTex.Load(int3(x, y, 0)));
        if (b && !inRun) { cnt++; inRun = true; }
        else if (!b) inRun = false;
    }
    uRowCnt[y] = cnt;
}

[numthreads(1, 1, 1)]
void csRowPrefix() {
    uint sum = 0;
    [loop] for (uint y = 0; y < WORK; y++) {
        uRowOff[y] = sum;
        sum += uRowCnt.Load(y);
    }
    uRowOff[WORK] = min(sum, MAXRUN);
}

// csRunEmit: 每 RUN 一个线程; 状态机循环内【只侦测不写UAV】(写在循环外一次,
//   规避 d3dcompiler "flattened side effect" 内部错误):
//   二分定位所属行 → 走行找第 nth 个游程边界 → 循环后单次 uRun[t] 写入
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
    uint x0 = 0, nx0 = 0, nx1 = 0;
    uint seen = 0;
    [loop] for (uint x = 0; x < WORK; x++) {
        bool b = slotBit(featTex.Load(int3(x, y, 0)));
        if (b && !inRun) { x0 = x; inRun = true; }
        else if (!b && inRun) {
            if (seen == nth) { found = true; nx0 = x0; nx1 = x; }
            seen++;
            inRun = false;
        }
        if (found) break;
    }
    if (!found && inRun && seen == nth) { found = true; nx0 = x0; nx1 = WORK; }
    if (found) uRun[t] = uint4(nx0, nx1, y, 0u);      // 循环外唯一一次写
}

// csStitch: 与上一行游程最佳重叠 ≥50% → 链接 (父指针), 否则=链头
[numthreads(64, 1, 1)]
void csStitch(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    if (i >= rowOffRd[WORK]) return;
    uint4 rn = runRd[i];
    if (rn.z == 0u) { uRunPrev[i] = 0xFFFFFFFFu; return; }
    uint lo = rowOffRd[rn.z - 1u], hi = rowOffRd[rn.z];
    uint best = 0xFFFFFFFFu;
    int bestOv = 0;
    [loop] for (uint j = lo; j < hi && j < MAXRUN; j++) {
        uint4 rp = runRd[j];
        int ov = (int)min(rn.y, rp.y) - (int)max(rn.x, rp.x);
        if (ov > bestOv) { bestOv = ov; best = j; }
    }
    if (best != 0xFFFFFFFFu) {
        int minLen = (int)min(rn.y - rn.x, runRd[best].y - runRd[best].x);
        if (bestOv * 2 < minLen) best = 0xFFFFFFFFu;        // 重叠<50% → 断链
    }
    uRunPrev[i] = best;
}

// 链的下一环: 下一行游程中 prev==cur 的第一个
uint chainNext(uint cur) {
    uint4 rc = runRd[cur];
    if (rc.z + 1u >= WORK) return 0xFFFFFFFFu;
    uint lo = rowOffRd[rc.z + 1u], hi = rowOffRd[rc.z + 2u];
    [loop] for (uint j = lo; j < hi && j < MAXRUN; j++)
        if (runPrevRd[j] == cur) return j;
    return 0xFFFFFFFFu;
}

// csChainEmit: 链头出发 → 草叶(kind3) 带宽度中心线曲线
//   (#8104: 放弃柳枝识别 — 森林槽链不输出; 树物理数据 = 树干+树冠曲线)
[numthreads(64, 1, 1)]
void csChainEmit(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    if (i >= rowOffRd[WORK]) return;
    if (SLOT < 0.5f) return;                    // 放弃柳枝: 森林槽无链曲线
    if (runPrevRd[i] != 0xFFFFFFFFu) return;                // 非链头
    float inv = 1.0 / WORK;
    // 走链: 长度/平均半宽/端点
    uint len = 0;
    float hwSum = 0;
    uint cur = i;
    uint4 head = runRd[i];
    [loop] while (len < 4u * WORK) {
        uint4 rc = runRd[cur];
        len++;
        hwSum += (rc.y - rc.x);
        uint nxt = chainNext(cur);
        if (nxt == 0xFFFFFFFFu) break;
        cur = nxt;
    }
    if (len < (uint)CHMIN) return;                          // 短链丢弃
    // 链平均绿优势门控 (双保险 #1694: 游程中心像素实际色度 — 纹理门控漏网
    //   的天空雾霭/水面残余链在此剔除; 阈=槽绿优势下限 GLO)
    float gSum = 0;
    uint gN = 0;
    cur = i;
    [loop] while (gN < 256u) {
        uint4 rc = runRd[cur];
        uint cxp = min((rc.x + rc.y) / 2u, WORK - 1u);
        gSum += featGreen(featTex.Load(int3(cxp, rc.z, 0)));
        gN++;
        uint nxt = chainNext(cur);
        if (nxt == 0xFFFFFFFFu) break;
        cur = nxt;
    }
    if (gN == 0u || gSum / (float)gN < GLO) return;
    float avgHWpx = hwSum * 0.5f / len;                     // 平均半宽(工作px)
    uint4 tail = runRd[cur];
    float midU = (head.x + head.y + tail.x + tail.y) * 0.25f * inv;
    float midV = (head.z + tail.z) * 0.5f * inv;
    uint kind = 3u, species;
    {
        // 草种归属: 最近草地实体
        float bd = 1e9;
        species = 4u;
        [loop] for (uint e = 512u; e < 1024u; e++) {
            float4 c = entRd[e * 4u + 2u];
            if (c.w < 0.5f) continue;
            float4 a = entRd[e * 4u + 0u];
            float d = (midU - a.x) * (midU - a.x) + (midV - a.y) * (midV - a.y);
            if (d < bd) { bd = d; species = (uint)c.z; }
        }
    }
    // 二次走链采点 (每 CHSTEP 行一点, 上限30 = 数组容量32-2)
    float4 pts[32]; uint np = 0;
    uint lastY = 0xFFFFFFFFu;
    cur = i;
    [loop] while (np < 30u) {
        uint4 rc = runRd[cur];
        if (lastY == 0xFFFFFFFFu || rc.z - lastY >= (uint)CHSTEP) {
            pts[np] = float4((rc.x + rc.y) * 0.5f * inv, (rc.z + 0.5f) * inv,
                             (rc.y - rc.x) * 0.5f * inv, 0);
            np++;
            lastY = rc.z;
        }
        uint nxt = chainNext(cur);
        if (nxt == 0xFFFFFFFFu) break;
        cur = nxt;
    }
    writeCurve(pts, np, kind, species);
}

// csFill7: uRunPrev 填充 (值=FILLVAL, 数量=FILLCNT)
[numthreads(256, 1, 1)]
void csFill7(uint3 id : SV_DispatchThreadID) {
    if (id.x < (uint)r3.z) uRunPrev[id.x] = (uint)r5.y;
}
